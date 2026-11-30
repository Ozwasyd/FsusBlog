# 作者文章列表与回收站

`/user/manage/article/list` 和 `/user/manage/article/trash` 复用现有作者工作区。服务器用有效站点会话与作者权限准入，再按会话作者筛选文章。每页最多 20 项，按稳定文章 ID 倒序。管理列表搜索标题或摘要，按大小写不敏感的字面子串匹配。v2 没有独立的私有摘要字段，管理列表取当前保存正文的前 200 个 Unicode 字符作为摘要。分类、标签和状态可以与关键字叠加。分页边界是上一页最后一条的 ID，每次读取重新检查权限。并发新增文章在刷新首页后可见。

活动管理列表已经应用的关键字也参与「按文章属性筛选」。属性查询在同一条 SQL 中以标题或摘要的字面匹配和全部属性条件取交集，结果区标出已应用的关键字，续页及保存视图保留该条件。

活动列表能进入实际编辑工作区。曾经发布而尚未重新发布的稿件显示已撤回。待定时发布只取同一作者、会话代次和当前稿件修订对应的任务。若已有公开版本且提交了新一次排期，取待定时发布状态。回收站展示本作者已软删除文章的当前修订摘要，包括标题、日期和分类标签。

作者可在活动列表确认移入回收站，并在回收站确认恢复为未公开稿件。软删除撤销现有公开版本并取消排期。投影发生故障时暂停公开服务，直到从已提交的状态重建。恢复创建新修订，保留移入回收站时的标题、正文、分类标签、私有属性及历史沿革。恢复后重新公开仍需单独发布。

两个页面从 `GET /api/v2/authoring/articles.aeds` 获取列表，使用 `match=title-summary`。省略 `match` 或传入 `match=title` 时仅查标题，供工作区文章栏等现有调用方使用。AEDS 帧 `32840` 输出 ID、修订、标题、状态、时间和分类标签。HTML 入口只返回应用壳并发送 noindex，API 响应使用 `Cache-Control: no-store`。移入和恢复分别通过 `POST /api/v2/authoring/delete.aeds` 与 `POST /api/v2/authoring/restore.aeds` 提交已有 `ArticleCommand` 帧，校验当前作者和预期修订。对同一命令的精确重试只执行一次。恢复返回新私有稿件的 `Draft` 帧。

独立 HTTPS 管理页的 **Article inventory** 提供跨作者活动列表和回收站。每次 GET `/api/v2/admin/identity/articles.aeds` 都复核当前管理员会话，响应禁止缓存。列表共用 AEDS 32840、原有关键字分类标签状态过滤和 ID 续页。排期只取文章所有者当前有效许可代次，归档仍由独立档案列表按私有发布坐标核对。管理页支持标题或摘要搜索以及键盘翻页。

已登录的管理员可在回收站使用 **Restore to draft**。Passkey 证明绑定文章 ID、预期修订和命令 UUID。事务重新核验当前授权，锁定软删除文章并恢复给原作者。新私有修订继承正文、摘要、分类标签、权利、附件引用及作者属性。审核记录和恢复事件同一事务写入。AEDS 33063 仅含文章 ID 和新修订。断连后可重试同一请求核对原回执。

启用管理员文章回滚时，回收站对有可核验旧发布的文章显示 **Restore former publication with Passkey**。管理员确认的是作者删除所撤回的确切公开修订和发布坐标。预览只显示旧公开标题。写入重新核对删除尾事件、预期修订、权利和公开附件。新发布拷贝原公开修订，保存过但从未发布的修改仍留在原私有历史。已有责任快照沿用来源，旧发布没有责任快照时记录本次管理员的授权理由及所确认的发布坐标。操作写入新发布、独立命令和 outbox，并允许同一授权管理员重试获取原回执。

管理页回收站还提供 **Delete permanently**（AEDS 33082–33084，Passkey Step-Up 动作 15，共用 `admin_article_trash_step_up` 与无外键幂等审计表 `admin_article_trash_purge`）：

- 预检端点 `GET /api/v2/admin/identity/articles/trash/purge/preview.aeds` 返回文章标题、预期修订、处置方式（`ArticleTrashPurgeDisposition`：`1 = HardDelete`，`2 = SealLedgerRetained`）及仍在引用该文章的画布数（`blockingCanvasCount`）。若任意 `canvas_node` 或 `canvas_link_plan` 仍引用该文章，预检标记阻塞并在 Step-Up `begin` 与 `execute` 均返回 `409 Conflict` 失败关闭。
- **从未公开发布过的纯私有草稿**（`publication_count = 0` 且无历史发布、评论、管理员回滚或阅读统计记录）：在单事务中按外键逆序物理删除文章、修订、私有属性、搜索倒排、定时排期、媒体引用与命令记录（保留 `private_media` 资产本体于媒体库）。
- **曾经公开发布过的文章**：写入不可逆封存戳 `article.purged_at` 并清理易失的作者索引、最近打开与排期，使其在所有列表、回收站、恢复、编辑、搜索、属性和画布入口彻底不可见且不可恢复；同时原样保留 `article_revision`、`article_publication_history`、`article_publication_canonical`、`article_publication_proof` 与 `article_publication_transparency`，确保离线 `FsusBlog.V2.Cli verify`、规范发布核验与透明日志校验完全通过。

v1 用 `/api/binary/admin/article` 的 ArticleList 帧提供独立管理员目录。V2 回收站分别提供恢复私有稿件、恢复公开发布与永久删除/封存。旧列表帧、旧 `/api/binary/admin/article/restore/{id}` 的协议兼容及批量管理仍待实现。 [v1 管理接口](https://github.com/Ozwasyd/FsusBlog/blob/2605b438eed8f16d12ddddf033d08a6fa18fcd12/src/backend/Modules/Endpoints/Binary/BinaryEndpoints.Articles.cs) · [v1 发布行为](https://github.com/Ozwasyd/FsusBlog/blob/2605b438eed8f16d12ddddf033d08a6fa18fcd12/src/backend/Services/ArticleService.LifecycleAndReadModels.cs#L113-L178)

旧恢复请求只有路径文章 ID，并复用绑定管理员会话的通用敏感证明。V2 公开恢复另需实际核对的删除修订、旧公开修订、发布坐标和命令 UUID。这些坐标参与 Passkey 和幂等校验。保持旧无请求体客户端需要补齐经过坐标核验的证明签发与回执关联。 [v1 客户端](https://github.com/Ozwasyd/FsusBlog/blob/2605b438eed8f16d12ddddf033d08a6fa18fcd12/src/frontend/src/api/article.ts#L257-L268) · [v1 证明校验](https://github.com/Ozwasyd/FsusBlog/blob/2605b438eed8f16d12ddddf033d08a6fa18fcd12/src/backend/Modules/Endpoints/Binary/BinaryEndpoints.cs#L108-L131)
