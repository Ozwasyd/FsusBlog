# FsusUI 接入与原生组件契约

> **角色**：前端与原生 Markdown 解析器集成契约
> **适用对象**：前后端维护者与发布构建人员
> **权威依据**：前端依赖版本与注册表配置以 [`src/Web/package.json`](../src/Web/package.json)、[`src/Web/pnpm-lock.yaml`](../src/Web/pnpm-lock.yaml)、[`src/Web/.npmrc`](../src/Web/.npmrc) 与 [`src/Web/vite.config.ts`](../src/Web/vite.config.ts) 为准；后端内嵌 C++ 标题解析器以 [`src/Server/Authoring/FsusMarkdown/UPSTREAM.json`](../src/Server/Authoring/FsusMarkdown/UPSTREAM.json) 与 [`src/Server/FsusBlog.V2.Server.csproj`](../src/Server/FsusBlog.V2.Server.csproj) 为准。

## 1. 前端 npm 包接入（GitHub Packages）

FsusBlog v2 前端通过 GitHub Packages npm 包 `@ozwasyd/fsusui@2.0.0-preview.3` 消费 FsusUI 组件、主题与原生 Markdown Wasm 运行时。包名和精确版本由依赖清单及锁文件共同固定，组件与设计基线对应上游标签 `v2.0.0-preview.3`，提交为 `635c5fab4b8a4b5c843b2a89876c66b31d93d210`。业务代码通过以下公开入口导入组件与运行时，**不得复制 FsusUI token 或以私有选择器掩盖上游缺陷**。

| 公开消费入口 | 用途 |
| --- | --- |
| `@ozwasyd/fsusui` | Vue 组件、插件与公共类型 |
| `@ozwasyd/fsusui/core` | 配置上下文与核心类型 |
| `@ozwasyd/fsusui/theme` | 主题读写与视图过渡同步 |
| `@ozwasyd/fsusui/icons` | 公开图标组件 |
| `@ozwasyd/fsusui/markdown` | Markdown 组件、原生渲染与坐标映射运行时 |
| `@ozwasyd/fsusui/styles/fsus.css`、`/styles/markdown.css` | 预编译主题与 Markdown 样式表 |
| `@ozwasyd/fsusui/locale` | `en`、`zhCN` 语言包及本地化类型 |

- [`src/Web/.npmrc`](../src/Web/.npmrc) 将 `@ozwasyd` 作用域路由至 `https://npm.pkg.github.com/`，仓库内不存放任何明文 Token。
- 首次联机安装或升级版本时，需提供具备 `read:packages` 权限的 GitHub Token（例如在 `~/.npmrc` 配置 `//npm.pkg.github.com/:_authToken=<TOKEN>`，或临时执行）：

```sh
cd src/Web
pnpm --config.//npm.pkg.github.com/:_authToken="$(gh auth token)" install --frozen-lockfile --ignore-scripts
```

- 本地离线恢复、类型检查与构建无需 Token：

```sh
cd src/Web
pnpm install --offline --frozen-lockfile --ignore-scripts
pnpm run typecheck
pnpm run build
```

- 组件名称、配置上下文、图标和编辑器类型以 `@ozwasyd/fsusui@2.0.0-preview.3` 的公开声明为准。升级时须同步核对业务消费入口、事件和暴露方法，并运行严格类型检查与相关浏览器流程。

## 2. 内置原生 Markdown Wasm 校验

`@ozwasyd/fsusui` 发布包在 `dist/wasm/` 内置 6 个原生 Wasm 产物（`ep_wasm.mjs/.wasm`、`markdown_basic.js/.wasm`、`markdown_simd.js/.wasm`）和 Markdown 重功能帧 `markdown-heavy-feature-frame.mjs`。Markdown 分段渲染的 renderer 和 parser Worker 随包发布在 `dist/workers/`，由 Vite 一起打包。包完整性由 `src/Web/pnpm-lock.yaml` 的 SHA-512 摘要锁定。

- [`src/Web/vite.config.ts`](../src/Web/vite.config.ts) 在构建与开发启动前 fail-closed 核验这 7 个运行时文件存在，缺失时拒绝启动。
- [`tools/build-release.sh`](../tools/build-release.sh) 核对已安装包、锁文件与 `UPSTREAM.json` 的包名、版本和完整性记录，并记录 7 个运行时输入的摘要。[发布包验证器](../tools/verify-release.py) 核对 3 个打包后的 `.wasm` 与记录的包内文件。

## 3. 后端内嵌 C++ Markdown 标题解析器

作者章节标题搜索依赖的 C++23 原生动态库 `libfsus_author_heading`（macOS `.dylib` / Linux `.so`）由 [`src/Server/FsusBlog.V2.Server.csproj`](../src/Server/FsusBlog.V2.Server.csproj) 直接编译本仓内嵌目录 [`src/Server/Authoring/FsusMarkdown/`](../src/Server/Authoring/FsusMarkdown/) 下的 7 个源码/头文件，随发布产物输出 MIT 许可 `licenses/FsusUI-MIT.txt`。

- 来源版本、精确提交 SHA、包完整性与逐文件 SHA-256 记录于 [`src/Server/Authoring/FsusMarkdown/UPSTREAM.json`](../src/Server/Authoring/FsusMarkdown/UPSTREAM.json)，对应 `@ozwasyd/fsusui@2.0.0-preview.3` 及其上游标签。
- 升级 `@ozwasyd/fsusui` 版本时，若上游 `vue/packages/wasm/markdown/` C++ 语法解析源码有变更，须同步更新 `src/Server/Authoring/FsusMarkdown/` 与 `UPSTREAM.json`，并运行 `dotnet build` 与作者搜索集成测试核验一致性。

前端构建与浏览器验收入口见 [Web 构建与端到端验证](web-validation.md)。
