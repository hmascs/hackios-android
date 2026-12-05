# HackiOS Native — 仅源码实验快照

**未启动完成。** 这是在 rootless AArch64 Android（Ubuntu proot）上直接执行 iPhone X / A11 的 iOS 16.5 `20F66` 用户态代码的兼容性实验。最新 `run108` 到达 dyld 中的读故障；未验证 launchd bootstrap 服务，也未观察到 SpringBoard 运行。`boot_verified:false`，`SpringBoard_ready:false`。

本仓库只提供自有实验源码、补丁生成脚本、测试源码和说明。**不提供构建、系统/固件镜像、Apple Mach-O 文件、dyld 共享缓存或已打补丁的二进制。** 这不是可安装系统，不是 Apple 或 Darling 的官方项目。该路线不使用 VM、QEMU 或 TCG，不修改宿主内核或安全策略；补丁只用于本地私有磁盘副本或实验进程的私有内存映射。

## 已实测与未实测

| 实验 | 可复述的结果 |
| --- | --- |
| `run105` | 验证只读 commpage 的两个页移位字段为 14；guest 把两处页大小初始化到 16 KiB。 |
| `run106` | 四次 Mach 匿名映射都按 16 KiB 对齐；四个守卫页都在各自映射范围之内。 |
| `run107` | 验证六次 `mach_absolute_time` 只更新 `x0` 并交付 64 位单调值；加入的 trap 89 分支未被触发。 |
| `run108` | 六个本地构建阶段通过；447 次派发、6,502 个 ptrace 停点。只修正一处私有映射上的 TLS 寄存器读取，原先的 `-8` 读故障消失，`proc_info` 仍返回 `ENOSYS`。新停点为 dyld PC `0x240063e18` 读 `0x41f`。受保护输入和私有磁盘副本的哈希未变。 |

这些兼容性结果不是启动成功的证据。`run108` 的下一步是核对新停点的指令和寄存器来源。上表为从本地回执提取的摘要，不包含原始寄存器流、机器路径或进程标识。

## 源码目录

- [`mach-patch44`](more-projects-lg2m73ip/mach-patch44/)：`run108` 的 worker、控制器、有限 Darwin syscall / Mach trap 派发器、实验驱动和后端生成脚本。
- [`first-stop10`](more-projects-lg2m73ip/first-stop10/) 与 [`codec-bridge`](more-projects-lg2m73ip/codec-bridge/)：原生 AArch64 ptrace 停点与帧转换。
- [`darwin-frame-contract-v1`](native-bootstrap-abi-q3aj2ej4/darwin-frame-contract-v1/)：帧 ABI 编解码和独立单元测试。
- [`patcher29`](patcher29/)：在本地私有 dyld 副本生成 TLS 补丁的脚本；不附输入或输出文件。

## 本地验证与依赖

不需要固件即可在有 C 编译器的环境里验证纯帧编解码（产物放在系统临时目录）：

```sh
codec=native-bootstrap-abi-q3aj2ej4/darwin-frame-contract-v1
out=$(mktemp -d)
cc -std=c11 -Wall -Wextra -Werror \
  "$codec/darwin_frame.c" "$codec/test_darwin_frame.c" \
  -o "$out/darwin-frame-test"
"$out/darwin-frame-test"
```

**完整实验不能从本仓库单独复现。** 保留了已有回执对应的源码和路径约定，没有把原环境宣称为可移植构建脚手架。运行前需要：

1. 原生 AArch64 Linux/Android 用户态，允许父进程追踪自己的子进程；Python 3、Clang、`ar`、OpenSSL 开发头及链接库。不需要跨过宿主的安全边界。
2. 与原实验匹配的 Darling 加载器源码树和原生服务构建树，含生成的 RPC 文件和 CMake 构建元数据。仅安装通用 Darling 并不能替代这套依赖。
3. 自行合法取得、仅本地使用的 `20F66` launchd 私有副本、dyld 私有副本及对应的全套 arm64 共享缓存。驱动对输入大小、SHA-256 与文件身份做校验；不要用其他版本绕过校验。
4. 核对 [`run_once.py`](more-projects-lg2m73ip/mach-patch44/run_once.py) 和 [`prepare.py`](more-projects-lg2m73ip/mach-patch44/prepare.py) 的本地路径；这些路径反映原试验布局。在满足依赖的本地副本中，应使用全新 `runNN` 名称执行 `MACH_EXPERIMENT_REPLY_SERVER=1 python3 run_once.py runNN`。不覆盖已有实验。生成的文件全部留在本地。

公开 ABI 对照见 [XNU 8796.121.2](https://github.com/apple-oss-distributions/xnu/tree/xnu-8796.121.2)。源文件已有 SPDX 标记保留原样；许可范围见 [LICENSES.md](LICENSES.md)。
