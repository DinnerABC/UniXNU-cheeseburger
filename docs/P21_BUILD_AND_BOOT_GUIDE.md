# P21 当前源码维护与构建边界

更新：2026-11-16。目标 iPadOS 17.7.11 / 21H461。当前状态见 [HANDOFF.md](../HANDOFF.md)，来源见 [BUILD_INPUTS.md](BUILD_INPUTS.md)，整理进度见 [计划](PROJECT_REORGANIZATION_PLAN.md)。

**本轮禁止任何构建、打包、VM恢复和设备操作。** 下文是未来操作条件，不是当前执行授权。根 `board.example=true` 保留；新参数化配方只做静态检查，尚未构建验证。

## 1. 当前入口与历史入口

- 权威源码：仓库 `package/BoardRuntime/`、`package/Userland/`、配置、补丁与脚本。XNU 编译只能在隔离本机磁盘树，不能在 NAS 全量构建。
- 当前兼容配方：`scripts/p21/recipe.py` 与 `config/p21/recipe.toml`；必须显式传项目根、本机输入配置与**新候选**，历史候选不能作为输出。该适配不是当前官方 `release` 合同。
- 编译入口：`scripts/p21-compile-atos-gate.py`，沿用 `P21_LOCAL_ROOT`、`P21_CANDIDATE`；默认本机树已封存，不能直接执行。
- 最近实机基线：`out/p21/p21-clean-verify-20261107/`；其原脚本保留作为来源证据，不原地更新或运行来覆盖旧产物。
- 旧 phone-ui-d2/touch-drive 流程完整原文见 [历史构建指南](history/P21_BUILD_AND_BOOT_GUIDE_THROUGH_20261113.md)，复制前 SHA-256 `0efb513eab84ce4c8885090f848c89970e324bef349674fda715b0e67b46f3cf`。其中相对路径按原仓库根解释；缺失的旧产物不可当当前候选。

## 2. 源码维护（本轮允许）

1. 检查实际 Git 状态，保留其他 agent 改动；先阅读固定官方及同版本源码。
2. 编辑权威源码/配置，不修改固定上游checkout或已验证候选。格式转换不等于runtime修复。
3. 新静态入口可执行路径、JSON/TOML解析检查；不运行preboot gate、release --check、fetch/tree/patches和会调用编译器的测试。
4. 用新的派生索引区分当前存在的产物、仅摘要与已删除证据。任何历史PASS都不能替代本轮构建验证。

## 3. 长期封存后的恢复（未来授权后）

本机 `/Users/dinnerabc/unixnu-p21/`、`/Users/dinnerabc/p21-build/` 已按此前授权归档并删除。NAS 输入：

- `backups/ipados17-recovery-20261107/build-cache/unixnu-p21.tar.gz`
- `backups/ipados17-recovery-20261107/build-cache/p21-build.tar.gz`
- 同目录 `verification.json`、`p21-build-verification.json` 是历史逐文件校验记录，不是本轮重新验证。

恢复前核对归档、目标不存在、目录/符号链接与权限。不能覆盖未来已创建的工作。还原后核对 `kits/cheeseburger` 链接、本机源码同步、补丁和候选路径。

2026-11-13曾从归档在临时目录重新完成XNU/prelink/payload/UEFI/boot及pins/preboot；记录 `out/repro-check-20261113/`。未实机启动，临时产物/构建树已清理。

p2 VM与固件overlay仍是必要输入；78层有序lower见 `config/p21/legacy-overlay.json`。模板不是完整VM备份。不得删除 `.l/p2` 或历史层并宣称能仅凭Git恢复。

Apple输入原地址、成员与历史哈希在 `out/p12/reference/ipsw/21H461/*.json`、`remote-index.json`；两个DMG/range-cache二进制已清理，donor `out/p12/inputs/A/kernelcache.macho` 保留。若未来需要重新获取，先核对固定URL/成员/哈希，不改版本。

## 4. 未来构建顺序（本轮不执行）

1. 恢复并核对本地树；使用实际来源、patch顺序、组件依赖和ABI；保持提供者互斥。
2. 在本机同步源码、编译并把实际kernel/记录回传新候选。保留编译锁、本地磁盘约束和guard。
3. 用同轮native kernel及固定donor运行官方prelink、原panic-screen流程；最终kernel需要独立validation，不能复用旧validation。
4. 用同轮kernel/ADT/seed/trust/addon/config生成payload和编译期identity头。
5. 创建独立VM upper/build，安装同轮identity头，重新编译实际EFI模块和FD；不改历史lower。所有新路径必须来自显式配置。
6. 扫描实际EFI kernel/ADT/payload pins、回读boot容器和DTB，保存新manifest。新代码未做此验证，不能使用历史产品哈希宣称等价。
7. 独立授权且完整门禁后，才考虑一次临时启动；设备身份、唯一ADB、上一boot日志、userdata/日志窗口边界必须重新确认。

## 5. 剩余资格缺口

- 根通用profile仍未表达全部板级配方和edk2-msm8998固件集成。
- 新适配保留历史decoder与overlay输入，未证明干净自包含重建。
- 当前官方统一package.sh/workflow合同与本机固定框架版本不同；本轮不机械复制、不启用Actions。
- 系统Metal abort/GPU合成未修复；空白userdata初始化与完整恢复未实机验证。
- 构建成功、离线校验、用户画面与设备日志是不同证据。当前文件不构成设备写入授权。
