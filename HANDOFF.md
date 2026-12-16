# 当前交接 · UniXNU-cheeseburger

更新：2026-11-16。此文件只保留当前摘要；历史记录原文在 [HANDOFF_THROUGH_20261113.md](docs/history/HANDOFF_THROUGH_20261113.md)，迁移前 SHA-256 为 `1e0ad664012de08dff56078016607fb3502328b82429f6c91ba98973a01239bf`（549,627 bytes，逐字复制）。历史文档中的相对路径按原仓库根解释，不是本页当前指令。

## 本轮范围与状态

- 用户授权：按照官方文档整理文档、配置和代码，**当前不进行任何构建**。计划和阶段进度见 [PROJECT_REORGANIZATION_PLAN.md](docs/PROJECT_REORGANIZATION_PLAN.md)。
- 当前检出 `p21-bootable`；整理前 HEAD `199a50c23e5bcd7832c6080bfc498927ed76a254`，当时 `main` 同指该提交。后续以实际 Git 状态为准。
- 当前目标 iPadOS 17.7.11 / 21H461；iOS 16 适配保留于 Git 历史/远端，相关本地候选已按此前授权清理，不能按旧路径直接运行。
- 本轮不构建、不打包、不恢复归档、不启动 VM、不操作设备、不启用 Actions、不提交或推送。新整理入口仅有静态检查资格，不能引用历史 gate 作为新代码的构建通过证据。
- 根 `board.toml` 保留 `example=true`。实际 P21 兼容构建链与官方通用完成合同仍不同，不解除 guard。

## 设备与最近实机结果

- 2026-11-16 审计时：唯一 ADB 服务 `tcp:localhost:5037`；ADB/Fastboot 未列出设备，无旧启动监视器。**当前手机模式未确认**，不能照抄历史 root Recovery 状态。本轮整理未再次查询设备。
- 最近用户确认进入 iPadOS 的候选：`out/p21/p21-clean-verify-20261107/uefi/boot-p21-up1.img`。
- 镜像 SHA-256：`53a9e34847c462b16f42baf02dd7f38dd1b4c96fe017a1802bf012bee8f703ba`；2026-11-16 只读审计重新计算一致。
- 启动回执：`out/p21/p21-clean-verify-20261107/logs/boot-once-20261107T151327Z/boot-attempt.json`；临时启动一次，预置 Recovery 标记，无主机重启帮助。约 252 s 返回，返回原因未确认，不归因为自动复位成功。
- 对应日志：`out/p21/persistent-logs/20261107T151747Z/`，boot `0x3c0f069a`，37 rounds、0 write errors。
- 原始窗口 SHA-256：`bf9815b36684cbd75253fe4b04124b24b3ce21460035b2e55588973323cbf55a`；审计重新计算一致。日志中仍有 DPU capture/handoff 异常，不表示系统 GPU 合成成功。
- 桌面/触摸已有用户观察；受控 A540/Metal AIR 渲染已有历史设备结果；**系统 GPU 合成未完成**，当前可用桌面使用 CPU 呈现。

## 构建环境与来源

- NAS 仓库为权威源码与保留产物；本机 `/Users/dinnerabc/unixnu-p21/`、`/Users/dinnerabc/p21-build/` 已封存，当前不存在。
- 恢复输入：`backups/ipados17-recovery-20261107/build-cache/`；恢复说明见 [P21_BUILD_AND_BOOT_GUIDE.md](docs/P21_BUILD_AND_BOOT_GUIDE.md)。恢复与构建留待后续授权，不在本轮执行。
- 2026-11-13 从归档完成 XNU、预链接、payload、p2 UEFI、离线打包及 pins/preboot 验证；记录在 `out/repro-check-20261113/`。**没有实机启动**；临时产物与还原树已清理。
- 固定 P21 官方框架 `.work/p21-official-framework`：`16e592abee8a550dec8154ed1f38b5ebc4f16213`，含本地适配，不能仅凭 HEAD 当作纯上游。
- 当前兼容构建仍依赖 donor、缓存、历史模板及 p2 的有序 overlay lower；不要清理 `.work/`、`.l/` 或旧候选输入。
- `sources.lock.json` 为早期研究锁，`unixnu.lock` 仅覆盖解析出的 Git sources，P21 inventory 为历史来源快照；彼此不能互换。新清单见 [BUILD_INPUTS.md](docs/BUILD_INPUTS.md)。

## 证据保留与限制

- 历史原始日志经此前授权清理；现存原始窗口和解码为 `20261107T123432Z`、`20261107T140833Z`、`20261107T151747Z` 三轮。其余摘要不能完整重建原始日志。
- 冻结目录与派生索引状态见 [EVIDENCE_INDEX.md](docs/EVIDENCE_INDEX.md)。不完整目录、仅哈希重建、摘要与完整冻结必须分开，不补造 manifest。
- 恢复材料与原项目在同一 NAS，不是独立介质备份；也不是完整 userdata 备份。空白 userdata 初始化 10 GiB Data 后进入系统仍未实机验证。

## 下一步

1. 先查看计划阶段状态和实际 diff；本轮尚未获提交授权，保留整理改动，不混入其他 agent 的改动。
2. 仅进行新增纯 Python 测试、配置解析、文档/路径和 diff 检查；不运行旧 gate、release --check、fetch/tree/patches、编译测试或设备脚本。
3. 后续独立授权后再恢复本地环境、同步源码，验证新配方完整构建和产物/pins一致性；通过之前不解除 guard、不启动候选。
4. 运行问题继续按同版本源码和首次失败排查，保持 CPU 呈现回退；本轮目录整理不宣称修复系统 Metal abort 或 GPU 合成。
