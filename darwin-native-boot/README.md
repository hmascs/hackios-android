# darwin-native-boot — 在 Android/AArch64 上原生执行 iOS 用户态

本目录是可以直接拿到、读懂、继续改的一份工程快照：**不用 TCG、不做整机虚拟化**，
在同一颗 ARM64 CPU 上直接执行原版 iOS 的 `launchd.ios` 与共享缓存里的系统库。

> 现状一句话：**未启动成功**。`launchd` 的 `main` 尚未进入，bootstrap、跨进程 Mach IPC、
> SpringBoard、显示输出都还没有证据。下面是「有什么、能干什么、卡在哪、怎么验证」。

---

## 1. 这是什么

Apple 的 iOS 用户态只能跑在 Darwin 上，因为它通过 `svc` 发的是 **Darwin syscall** 和
**Mach trap**，Android 的 Linux 内核不认识。这里有两套互补的实现：

| 路线 | 目录 | 做法 | 现在到哪 |
|---|---|---|---|
| A. 跟踪器翻译 | `src/` | 用 `ptrace` 在每条 `svc` 上拦截，把 Darwin 调用翻译成宿主调用，再回填寄存器 | dyld 早期初始化通过，卡在 libdispatch 初始化 |
| B. Darling 服务端 | `tools/`（配合 Darling 树） | 用 Darling 的 `libsystem_kernel` + `darlingserver` 在用户态提供 syscall / Mach IPC | `launchd.ios` 能加载 35 个镜像，卡在一个缺失符号 |

两条路都不是“虚拟机”：没有指令翻译，guest 指令就是本机指令。

### 关键 ABI 事实（都已实测，不是推测）

- Darwin 调用号放在 **`x16`**，不是 Linux 的 `x8`；指令是 `svc #0x80`。
- 负数 `x16` 是 Mach trap（例如 `-19` = `_kernelrpc_mach_port_mod_refs_trap`）。
- 失败时置 carry 位，`x0` 返回 errno。
- `mrs xN, TPIDRRO_EL0` 在本机恒为 0（这会打断 guest 的 TSD 读取），而 `TPIDR_EL0` 里放的是 guest TSD 基址。
- arm64 的 `PTRACE_PEEKTEXT/POKETEXT` 一次搬 **8 字节对齐字**，改单条指令必须读-改-写，否则会误伤相邻指令。

---

## 2. 现在能干什么（可复现的能力）

以下每一条都有真机运行回执支撑，回执以 JSON 事件流形式输出（`{"event": ...}` 每行一条）。

1. **把原版 Mach-O 映射并执行**：`launchd.ios` + 20F66 共享缓存（44 个分片）私有映射，
   `__TEXT` 起于 `0x100000000`，dyld 起于 `0x240000000`。
2. **翻译并回填 BSD/Mach 调用**：`open/openat/read/write/close/mprotect/mmap/fstat/statfs/
   sysctl/getentropy/bsdthread_register/kevent_qos/kevent_id/...`。
3. **设备与根文件系统**：`/dev/null` 直通宿主；`/dev/console` 复制 stderr；根目录 `statfs64`
   用宿主数据回填 Darwin `statfs` 结构（块大小 4096）。
4. **对 APFS 专用查询诚实返回**：`fsctl(0x40084a6a)` 返回 `ENOTTY`，让 dyld 走既有回退，而不是撒谎成功。
5. **TSD 家族批量修正**：扫描私有可执行映射里的 `mrs xN, TPIDRRO_EL0`，改写为 `TPIDR_EL0`
   等价编码，逐站点读回校验（实测 24,376 站点，`failed=0 skipped=0`）。
6. **libdispatch 分配器 CPU 索引修正**：两处 `tpidr_el0` 的低位被当 CPU 索引，改为索引 0，
   写入后读回校验。
7. **workqueue 起步**：接收 `workq_kernreturn(0x400)` 配置并保存；建立唤醒通道（`eventfd`）；
   接收 `EVFILT_USER` / `EVFILT_MEMORYSTATUS` / `EVFILT_WORKLOOP` 请求；
   验证跨宿主线程能收到唤醒 token。
8. **崩溃取证**：`tools/crashtrace.c` 在致命信号处打印 PC/SP/LR/故障地址/所属映射/栈字，
   Darling 路线的 `pc=0` 崩溃就是它定位的。

### 明确「还不能」的

- 真实 workqueue worker 没有启动；`kevent_id` 目前返回 `ENOTSUP`。
- 能力位 `0x4000001e / 0x4000005e` 只在**诊断构建**里返回，属于实验开关，**不是实现**。
- 没有任何非空 Mach 发送权的证据（调试端口回包里端口名为 0）。
- 没有 `launchd main`、没有 bootstrap、没有跨进程服务 IPC、没有 SpringBoard。

---

## 3. 怎么跑

依赖：AArch64 Android + rootless Ubuntu（proot 亦可）、`clang`、`python3`、
一个 Darling 树（提供 `mldr` 与 `darlingserver`），以及一份私有 iOS 16.5 20F66 运行时
（`launchd.ios`、`dyld`、共享缓存）。**这些 Apple 二进制不在本仓库里，需自行准备。**

```bash
# 路线 A 单次实验（每轮新建 runNN 目录，禁止复用历史目录）
cd src
set -o noclobber; test ! -e runNN
MACH_EXPERIMENT_REPLY_SERVER=1 timeout 900 python3 run_once.py runNN >runNN-driver.stdout 2>&1

# 看摘要
python3 events.py runNN/probe.stdout --event native_dispatch_summary --raw
```

判读要点：**不要用进程退出码判断是否启动成功**，只看事件流里的
`native_dispatch_summary`（`boot_verified` 恒为 `false` 直到真正有里程碑证据）。

---

## 4. 哪里能改（按目的索引）

| 想做的事 | 改这里 |
|---|---|
| 新增/修改一个 Darwin 调用或 Mach trap 的翻译 | `src/dispatch.inc`（`native_bsd_callback` / mach 分支） |
| 改 guest 内存布局、缓存映射、TSD 扫描 | `src/dispatch.inc`（`prepare_*`、`sweep_guest_cache_tsd`） |
| 改跟踪器状态机（stop/entry/callback/commit 阶段） | `src/dispatch.inc` 的 `dispatch_mprotect` 与 `resume_dispatch` |
| 改宿主侧初始化与握手 | `src/controller.c`、`src/worker.c`、`src/protocol.h` |
| 改 Mach 回复后端 | `src/reply_backend.py` |
| 改实验编排、构建参数、限流 | `src/run_once.py`、`src/prepare.py` |
| 事件流解析 / 自定义断言 | `src/events.py` |
| 重启可恢复范围（MIG 8000/8001）编码 | `src/restartable_wire.h` |
| 崩溃取证 | `tools/crashtrace.c` |

**改之前请先读**：`dispatch.inc` 顶部的 ABI 注释（`x16` 选择子、carry、`PTRACE_PEEKTEXT` 对齐规则）。
这几条是最容易踩的坑。

### 追踪器状态机（最容易改坏的地方）

`D_ENTRY → D_SKIP_EXIT / D_CALLBACK → 提交帧 → D_ENTRY`。约定：

- `D_CALLBACK` 阶段要求 PC 落在宿主映射内（`authenticate_host_pc`），否则判为来源不符并中止。
- 想改变 guest 的下一条指令，要在**提交阶段**改写帧（`workq_service_apply` 就是这么做的）；
  在回调阶段直接跳走会和状态机冲突。

---

## 5. 当前状态：卡在哪

### 路线 A（`src/`）
停在 libdispatch 初始化。实测链条：

1. `pthread` 注册通过（56 字节结构，`tsd_offset=224`）；
2. libdispatch 要求能力位 `0x4000001e`，之后又要求 Kevent WORKQ 支持；
3. 我们收到的 `bsdthread_register` 入口地址其实是 **cold abort 桩**（`stp xzr,xzr,[sp,#-16]!`
   紧跟 `bl` 和 `brk #1`），把线程推进去只会中止——所以“进了 worker”不成立。

缺的是：**真实 worker 线程 + 事件投递 + 请求完成**这三件事。它们需要内核级语义，
不能靠返回假值绕过。

### 路线 B（`tools/` + Darling）
`launchd.ios` 能加载 **35 个镜像**（`dyld: load ...` 逐条可见），随后停在：

```
symbol '__os_feature_enabled_impl' not found,
expected in '/usr/lib/libSystem.B.dylib'
```

这是**两级命名空间绑定**，dyld 不会跨库回退。已试过并失败的补符号方式：

- `DYLD_INSERT_LIBRARIES`：注入**生效**（镜像数 35→36），但绑定不认（必须用 guest 路径 `/usr/lib/...`）。
- `llvm-install-name-tool` 改 install name：`unsupported load command (cmd=0x1e)`。
- 再导出包装库：`ld64.lld` 报 `libSystem 是 macOS 平台，与 iOS 目标冲突`。

**已验证的突破口（本轮实测）**：把 `launchd` 私有副本里 chained-fixup 导入记录的
`lib_ordinal` 改成 `0xFE`（flat lookup），再配合 `DYLD_INSERT_LIBRARIES` 注入自建 shim，
符号就能被解析。实测按顺序推进了 4 个缺失符号：

```
__os_feature_enabled_impl → __os_log_simple_reinit_4launchd → __os_log_simple_send
→ __os_trace_update_with_datavolume_4launchd → _ccder_blob_decode_len
```

要点：Mach-O 符号名比 C 标识符多一个前导下划线（C 里写 `_os_feature_enabled_impl`
才能导出 `__os_feature_enabled_impl`），写错就会一直报 not found。
这类改动只碰私有副本，不动原始固件。

---

## 6. 约束（硬性）

- 不用 TCG、不做整机虚拟化；允许参考/复用不依赖 TCG 的 QEMU 组件。
- 不修改宿主内核、不改安全策略。
- Apple 二进制**只能**在私有副本 / 实验进程私有映射里改动；不得覆盖原始固件或历史实验目录。
- 不提交 Apple 二进制、IPSW、共享缓存、`.symbols`、构建产物、运行日志。
- 判定成功必须有**逐里程碑回执**，不能用“进程退出码 0”代替。

## 7. 许可

本目录代码按仓库根的 `LICENSES.md` 执行；其中源自 Darling 的部分遵循 GPL-3.0-or-later，
其余为本项目独立实现。未包含任何 Apple 源代码或受限材料。
