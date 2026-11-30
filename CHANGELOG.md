# 变更日志

> **角色**：版本变更记录
> **适用对象**：部署者、站点管理员与维护者
> **权威依据**：本文件按 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/) 风格记录面向发布的重要变更；当前发布门槛与已知剩余边界见 [发布就绪矩阵](docs/releases/readiness.md)。

## [Unreleased]

## [2.1.0] - 2026-11-30

### 新增

- **统一账户、Passkey 与单会话安全模型**：将普通读者（`role = 'user'`）与管理员（`role = 'admin'`）统一至 `blog_user`、`passkey_credential`、`user_session` 与单一会话 Cookie（HTTPS 下为 `__Host-FsusSession`，本机回环开发为 `fsus-v2-session`）；单域名规范来源下统一 `/login` 登录与首枚 Passkey 绑定入口，支持 `FSUSBLOG_ADMIN_ENABLED=false` fail-closed 禁用后台路由、离线 CLI 角色授予/升降级（`admin-identity bootstrap|promote|demote`），以及管理员评论免 PoW 直发与固化官方 `作者`/`管理员` 徽章。
- **回收站永久删除与账本安全封存**：新增 `article.purged_at`、无外键审计幂等表 `admin_article_trash_purge`、AEDS v2 帧 `33082–33084` 与 Passkey Step-Up 动作码 `15`；支持从未发布草稿的物理删除（保留 `private_media`）与曾发布文章的永久封存（从活动/回收站/恢复/编辑器/检索全路径移除，同时保持 `article_publication_canonical` 与透明日志 100% 完整可验签），存在 Canvas 节点或链接计划引用时 fail-closed 返回 `409 Conflict`。
- **内置默认 Favicon 与 PWA 图标包**：随仓交付明暗自适应 `favicon.svg`、多尺寸明暗 PNG/ICO、Apple Touch Icon、Safari 单色 `mask-icon`、`browserconfig.xml` 与 4 枚默认 PWA/maskable 图标；在全部公开、认证、读者与管理页面壳及 `/manifest.webmanifest` 自动输出并支持按组静默覆写，同时在安全响应头管线内提供 `GET`/`HEAD /favicon.ico`。
- **私有资产库界面重构与后台导航集成**：将 `/admin/assets` 集成至管理后台主导航与写作入口，重设计 `PrivateMedia.vue`（拖拽/暂存预览、网格/列表视图切换、文件名筛选、并发受限的按需缩略图加载、原生 `<dialog>` 键盘/翻页预览与删除确认弹窗）。
- **创作工作区与公开界面体验优化**：统一 `/admin` 与 `/user` 工作区页眉比例与窄屏抽屉导航，新增公开导航/搜索栏展开动效、编辑器元信息栏集成 Markdown 导入（修复 IME 与 Frontmatter 处理）、一键保存并发布、草稿恢复 `FsusDialog` 弹窗、脏草稿 Inspector 摘要可编辑与锁态提示、工作台侧栏与属性内联表单动效、`ArticleLibrary` 状态筛选迁移至 `FsusSelect`，以及 `#app:empty` 预挂载启动指示器。
- **工程架构分层与在线/离线隔离基线**：确立 .NET 10 / C# 14 模块化单体解决方案 [`FsusBlog.V2.slnx`](FsusBlog.V2.slnx)（`Contracts`/`Core`/`Platform`/`Storage`/`Server`/`Cli`/`PluginWorker`）、统一 PostgreSQL 18 Schema（`src/Cli/Schema/01..04*.sql`）、单机独占租约与不可变 `PublicSnapshot`、跨栈 AEDS v2 协议与三模式全文检索（`server`/`auto`/`local`）、万节点 Canvas、多格式异步导出、评论全生命周期与双人申诉复核、站内信/实时唤醒、公开验证密钥、透明日志、每日 Merkle 检查点、文档体系与 MIT 许可。

### 变更与移除

- **升级 FsusUI 至 `v2.0.0` 正式版**：前端升级至 GitHub Packages 锁定的纯 ESM `@ozwasyd/fsusui@2.0.0`（对应 `Ozwasyd/FsusUI` `v2.0.0` / `5629dc6d074759085d5ec657c6ba156e88575465`），全面采用原生 `Fsus*` 组件与 `--fsus-*` 规范 token（彻底移除 `@ozwasyd/element-plus` 与 `--el-*` 残留），同步更新内嵌 C++23 标题解析器源码（`src/Server/Authoring/FsusMarkdown/`）与 `UPSTREAM.json` 逐文件 SHA-256 收据。
- **构建版本元数据对齐**：通过 [`Directory.Build.props`](Directory.Build.props) 与 [`src/Web/package.json`](src/Web/package.json) 将服务端/CLI 与前端构建版本号对齐至 `2.1.0`。
- **V1 退役与旧迁移移除**：FsusBlog v1 正式退役并仅作只读历史参考，仓库已移除 V1 离线数据迁移命令与转换工具。
