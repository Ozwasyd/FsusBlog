# 发布就绪矩阵

> **角色**：发布治理状态
> **适用对象**：发布负责人与核心维护者
> **权威依据**：本页概括当前 v2 主干的功能实现状态与正式发布前的退出边界；面向版本的变更摘要见 [`CHANGELOG.md`](../../CHANGELOG.md)。

V1 已退役。历史旧数据以只读归档保留，仓库已移除 V1 离线迁移工具；V1 旧运行链复刻、全量旧库导入与旧凭据延续不再作为 v2 发布门槛。最终正式发布需在同一冻结提交上完成目标平台复验、发布包校验与容量验收。

---

## 域级就绪状态

| 领域 | 当前已实现并覆盖的核心范围 | 正式发布前仍需收口的边界 | 主要验证入口 |
| --- | --- | --- | --- |
| **工程架构与数据层** | 7 个 .NET 10 工程分层（`Contracts`/`Core`/`Platform`/`Storage`/`Server`/`Cli`/`PluginWorker`）、统一 `01..04*.sql` Schema、只读启动准入、单机独占 PostgreSQL 租约、物理备库升主与 `pg_rewind` 演练、备份指纹与恢复核验 | 目标生产平台的密钥运维交接与外部仲裁/多节点编排规范 | `dotnet build FsusBlog.V2.slnx -c Release --no-restore`<br>`tests/Integration/Migration/verify.sh`<br>`tests/Integration/Migration/backup-candidate.sh`<br>`tests/Integration/Migration/physical-standby.sh` |
| **协议与搜索** | AEDS v2 二进制帧生成（C#/TS/C++ 同步）、Wasm 差分验证、本地 FSPK v4 分片 + IndexedDB 复用 + FSPT 增量补丁、宽语料暂存分片、零数据库查询的服务端 FAS4 及 `auto`/`local`/`server` 三模式 | C11 满档两项固定查询试词、百万篇在线查询门槛与跨档趋势复验 | `./tools/protocol-test.sh`<br>`tests/Integration/` 搜索套件 |
| **公开阅读与分发** | 首屏 HTML + 水合一致性、公开站点 SEO/合规配置及管理后台热覆写、内置默认 Favicon/PWA 图标包、静态站点页与在线编辑、RSS/Atom/JSON Feed、Sitemap、可见阅读证明计数、热门榜单、无追踪 30 日流量统计、显式公开图片与封面、签名外观主题与字体 | 公开附件网关完整预算复验 | `tests/EndToEnd/run-native.sh`<br>`tests/EndToEnd/run-admin-tls.sh` |
| **身份与安全模型** | 统一单域名规范源架构（`FSUSBLOG_ADMIN_ENABLED=false` fail-closed 禁用后台）、统一 `blog_user`/`passkey_credential`/`user_session` 与单会话 Cookie（`__Host-FsusSession` / `fsus-v2-session`）、离线 CLI 角色变更（`admin-identity bootstrap\|promote\|demote`）、多设备 Passkey、TOTP MFA、Recovery Key、持久续期链、管理员 Passkey Step-Up、Scoped PoW（含管理员评论豁免与官方徽章）、一键生成 CSPRNG 密钥 | 生产公网证书与真实外网拓扑验证；通用动态风险评分与强匿名运行时（按需单列范围） | `tests/EndToEnd/run-admin-tls.sh`<br>`tests/EndToEnd/run-native.sh` |
| **创作、属性与 Canvas** | 基于 `@ozwasyd/fsusui@2.0.0` GA 的持久双栏工作区与快速切换、离线 IndexedDB 草稿日志恢复、文章库/回收站恢复与永久删除封存、私有资产库与后台导航集成、定时发布、私有修订历史与比较、管理员回滚与归档再发布、八种封闭属性（千字段万篇实测）、保存视图、作者全文/章节/属性检索、万节点 Canvas 与可移植包、HTML/Markdown/DOCX/EPUB/PDF 异步与多图导出 | 富编辑器完整跨组状态与命令面板输入法上游依赖（FsusUI #1083）、完整无障碍读屏实测 | `tests/EndToEnd/run-native.sh`（各 `FSUSBLOG_TEST_FLOW`）<br>`tests/Integration/` 创作套件 |
| **社区评论与沟通** | 公开评论树与永久链接、受控登录投稿与直接回复（Classic PoW）、作者编辑/删除/申诉、双人独立申诉复核、批量审核、评论修订与审核时间线、举报去重、站内信/工单、WebSocket 实时推送、一次性订阅取消 | 外部邮件/订阅投递提供方集成、管理员全事件广播 | `tests/EndToEnd/run-inbox-native.sh`<br>`tests/EndToEnd/run-admin-tls.sh` |
| **完整性与离线扩展** | `/integrity/keys.json` 公开密钥清单、原生发布证明与权利快照、浏览器独立验签、透明日志头与外部锚定、systemd 独立只读账户每日 Merkle 检查点、macOS/Debian ARM64 离线签名纯 Markdown 插件宿主与作者端预览授权 | 生产定时器与外部独立时间见证落地；通用在线插件 Hook 与 IO broker | `tools/verify-publication-*.mjs`<br>`tests/Integration/Migration/extensions.sh`<br>`tests/Integration/Migration/linux-managed-plugin-flow.py` |
| **发布包与性能容量** | 锁定依赖框架依赖发布包（`tools/build-release.sh`）、SHA-256 清单与完整 Git bundle 验证、Debian ARM64 同包冷启动与重启一致性验证、900 秒堆硬上限长测零热读数据库调用 | **V2 首发阻断项**：在最终冻结提交上完成单机两轮直连、两轮 TLS 短档，以及 900 秒 TLS 长测；首发流量上限取单机已验证容量与公网实测承载能力两者中较低者，并保留余量。独立双机万级容量验收后置；Docker 验收仍由外部目标环境执行并单列结果 | `tools/build-release.sh`<br>`python3 tools/verify-release.py`<br>`tests/Performance/run.sh` |

---

## 最终冻结发布的退出清单

发布候选打标前，必须在同一冻结提交上顺序核验并归档结果：

1. **静态与单元门禁**：`dotnet build FsusBlog.V2.slnx -c Release --no-restore`（0 警告 0 错误）、`Core.Tests`、`Platform.Tests`、`./tools/protocol-test.sh`、`pnpm --dir src/Web typecheck && pnpm --dir src/Web build`、`python3 tools/check-docs.py`。
2. **实库与浏览器闭环**：隔离 PostgreSQL 18 完整集成测试、CLI 迁移/备份/物理备库套件，以及桌面 + 移动（明暗主题）真实浏览器端到端回归。10 万篇 Nightly 在短暂连接或租约中断后从同一语料的已提交检查点恢复，所有写入尝试共用 90 分钟时限。完整回读和 HTTP 检查通过且临时库清理完成后才记为通过。
3. **发布包完整性**：`tools/build-release.sh` 产出并独立核验 `SHA256SUMS`、`payload.sha256`、`history.bundle`（空裸库 `git fsck --full`）与目标 Linux/macOS 实机冷启动和重启一致。
4. **容量与长稳验收**：按[单机首发验收](../../tests/Performance/README.md#4-单机首发验收)在目标部署规格上测定并复核首发流量上限，归档直连和 TLS 各两轮、900 秒 TLS 长测及独立的公网验证结果。不要求首发达到 10,500 QPS；没有独立双机记录时，双机专项标记为未验收。
