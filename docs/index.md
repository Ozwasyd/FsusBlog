# FsusBlogV3 Documentation Index

> **Role**: Central documentation navigation index
> **Audience**: Operators, maintainers, contributors, and automated agents
> **Authority**: This index routes to active documentation without redefining contracts; documentation structure and automated parity gates are governed by [Documentation Architecture and Writing Policy](development/documentation-policy.md).

## Repository Entry Points

- [Project Overview and Quick Start](../README.md)
- [Engineering & Agent Boundaries (`AGENTS.md`)](../AGENTS.md)
- [Contributing Guide](../CONTRIBUTING.md)
- [Security Policy](../SECURITY.md)
- [Changelog](../CHANGELOG.md)
- [MIT License](../LICENSE)

## Architecture & Native Engine Specifications

- [System Architecture Overview](architecture/overview.md)
- [C++23 Modules and Build System](architecture/modules-and-build.md)
- [Native HTTP/1.1, WebSocket, and HTTP/2 (`h2c`) Architecture](architecture/native-http2.md)
- [Native PQ-TLS 1.3 and HTTP/3 (QUIC v1 + TLS 1.3 + QPACK) Architecture](architecture/native-http3.md)
- [Concurrency, RCU Snapshots, and Caching Architecture](architecture/concurrency-and-snapshots.md)
- [Vue SFC Build Artifacts](architecture/vue-sfc-artifacts.md)
- [PostgreSQL 18 Wire Engine and Async Scheduler](architecture/pg-wire-and-scheduler.md)
- [AEDS v2 Binary Wire Protocol](protocol.md)
- [Single-Instance Publication Lease and Handoff](publication-lease.md)

## Technical Reference Catalogs

- [Runtime and Deployment Configuration Reference](reference/configuration.md)
- [CLI and Plugin Worker Reference](reference/cli.md)
- [PostgreSQL 18 Schema Reference](reference/schema.md)
- [API, Routes, Headers, and Cookies Reference](reference/api-and-routes.md)

## Deployment, Operations, Frontend & Governance

- [Production Deployment Guide (Caddy / Nginx / Docker / systemd / Native H3)](../deploy/README.md)
- [PostgreSQL 18 Offline Operations, Backup, and Legacy V1 Migration](migration.md)
- [FsusUI Frontend Integration and TypeScript Contracts](fsusui.md)
- [Web Build and End-to-End Validation](web-validation.md)
- [Testing, Concurrency Probes, and Benchmarks](development/testing-and-benchmarks.md)
- [CI Pipeline Guide](development/ci.md)
- [Documentation Architecture and Writing Policy](development/documentation-policy.md)
- [Release Readiness Matrix](releases/readiness.md)

## Functional Domain Contracts (`docs/product/`)

### Public Reading, Search & Authoring (V2 Core)

- [Public Reading, Feeds, Read-Proof, and Traffic Analytics](product/public-reading-and-feeds.md)
- [Three-Mode Public Search and Author Full-Text Search](product/search-engine.md)
- [Unified Identity, Passkey, MFA, Recovery Key, and Step-Up Authentication](product/identity-and-authentication.md)
- [Authoring Workspace, Revisions, Properties, Canvas, and Governance](product/authoring-and-canvas.md)
- [Private Media, Public Article Media, and Multi-Format Document Exports](product/media-and-exports.md)

### Community, Integrity, Appearance & Extensibility

- [Public Comments, Scoped PoW, Moderation, and Dual-Control Appeals](product/comments-and-moderation.md)
- [Private Inbox, WebSocket Wake Streams, and Site Subscriptions](product/inbox-and-subscriptions.md)
- [Content Integrity, Publication Proofs, and Transparency Log](product/integrity-and-transparency.md)
- [Signed Appearance, Theme/Font Registries, and Customization Profiles](product/appearance-themes-and-fonts.md)
- [Plugins, Offline Platform Worker, and Online JS/Lua Runtime](product/plugins-and-extensions.md)

### V1-Fusion Security, Privacy, Moderation & Operations (`sql/05-v1-fusion.sql`)

- [Post-Quantum Anonymous Comments (ML-DSA-65 & SHA-384 Timed Mix-Pool)](product/zk-anonymous-comments.md)
- [Content Filter, Anti-Spam Model, and Multi-Region Legal Moderation](product/content-filter-and-regional-moderation.md)
- [WAF Shield, 8-Provider Security Challenges, and Hash-Chained Audit](product/waf-challenges-and-audit.md)
- [Cluster Ops, Redis L2, Observability, Deployment Fence, Vault, and AOT SSR](product/cluster-observability-vault-and-ssr.md)
