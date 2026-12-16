# 项目整理计划 · 2026-11-16

## 背景与目标

按用户批准的官方文档审计措施执行：当前源码、状态、构建配方与证据分层；保留实机成果和原始历史输入。官方依据：[原地迁移](https://github.com/UniXNU/UniXNU/blob/4a654d1f31662f18ab94391a4f0297b17b9bb2fe/docs/zh/porting/migration.md)、[设备仓库](https://github.com/UniXNU/UniXNU/blob/4a654d1f31662f18ab94391a4f0297b17b9bb2fe/docs/zh/porting/device-repository.md)。网站部署 SHA 未确认；本机固定框架仍为 `16e592ab…`，不升级检出。

## 本轮边界

- 仅分析与修改文档、配置、代码；不构建、不打包、不生成 kernel/payload/image/EFI/Metal 产品。
- 不恢复归档、不启动 VM、不下载、不查询或操作设备，不运行 gate、release --check、fetch/tree/patches 或编译测试。
- 保留 `example=true`、硬件地址、ABI、参数、存储布局、安全检查及 runtime 实现。
- 不覆盖历史候选脚本、冻结 manifest、镜像、raw log 或上游源码；不清理 out/.work/.l/backups。
- 不启用 Actions，不发布、不提交、不推送。结束保留 diff，提交另需明确授权。
- 允许纯 Python 自包含测试、静态解析、只读路径检查及显式更新派生文档索引；不把静态 PASS 说成构建或实机 PASS。

## 顺序与验收

| 阶段 | 修改范围 | 验收 | 状态 |
| --- | --- | --- | --- |
| 1 状态归一 | 外层规则、README、HANDOFF、package说明、构建指南 | 历史交接逐字保留；当前系统/候选/设备边界一致 | 进行中 |
| 2 来源清单 | BUILD_INPUTS、config/p21、只读布局检查器 | 来源/用途/保护/可再生明确；无隐式写入 | 待完成 |
| 3 配方版本化 | scripts/p21、编译/头恢复入口 | 显式路径、无导入副作用、拒绝历史输出覆盖；不执行配方 | 待完成 |
| 4 证据索引 | 索引生成器、派生INDEX、证据说明 | 全目录覆盖；缺manifest/原始日志删除/哈希重建分开 | 待完成 |
| 5 设备记录 | porting、local示例、固件清单、官方差异 | paths指向真实实现；状态不提高；未完成合同明确 | 待完成 |
| 6 静态验收 | 新纯Python测试、AST/TOML/JSON/链接/diff检查 | 受保护输入未变；无构建/设备操作 | 待完成 |

### 实施要点

1. 旧交接归档为 `docs/history/HANDOFF_THROUGH_20261113.md`，SHA-256 `1e0ad664012de08dff56078016607fb3502328b82429f6c91ba98973a01239bf`；历史相对路径按原仓库根解释。根只留最新摘要。
2. 区分早期 `sources.lock.json`、fetch 的 `unixnu.lock` 与 P21历史inventory；本地上游修改需要补丁及实际哈希，不能仅用HEAD证明内容。
3. 参数化候选/本地树/framework/donor/seed/DTB/VM输入，复用官方 prelink、现有 bundle 和全部身份校验。legacy decoder、harness、78层 overlay 清单保留；不压平VM，不宣称自包含。
4. 根据历史 manifest 生成派生索引，不调用 freeze、不补造manifest；副本存在/尺寸检查不等于哈希验证。
5. 最新官方package脚本/workflow合同与本机旧框架差距显式待办，本轮不复制无法执行的新入口或启用CI。

## 静态检查与后续

新增测试只使用小型临时fixture，不调用编译器/网络/VM/设备。使用 `ast.parse` 而非生成pyc的编译检查。文档和代码检查结果在完成后追加到本页与根交接。

未来需要单独授权：恢复本机环境、完整构建新配方、校验真实产物及EFI pins、再考虑设备启动。通过以前保留guard；历史镜像成功不证明新脚本等价。
