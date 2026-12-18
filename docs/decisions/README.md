# Architecture Decision Records

Each significant, hard-to-reverse engineering decision gets one ADR in this folder.

## Convention

- File name: `NNNN-kebab-case-title.md` (four-digit, zero-padded, never reused).
- Sections, in order: **Status** (Proposed / Accepted / Superseded by NNNN), **Date**, **Context**,
  **Decision**, **Consequences**, **Sources** (primary sources: official docs, release pages,
  package registries).
- An ADR is not edited after acceptance except to change its status; a new ADR supersedes it.

## Index

| ADR | Title | Status |
| --- | --- | --- |
| [0001](0001-toolchain-baseline.md) | Toolchain baseline | Accepted (provisional) |
| [0002](0002-repo-layout-container-ci.md) | Repository layout, container-first CI and PR gates | Accepted (CI-on-GitHub parts superseded by [0008](0008-local-only-ci.md)) |
| [0003](0003-github-repository-settings.md) | GitHub repository and branch protection settings | Superseded by [0008](0008-local-only-ci.md) |
| [0004](0004-engine-durability-and-order-state.md) | Engine durability, order state, crash points and controls | Accepted |
| [0005](0005-values-identifiers-and-socket-protocol.md) | Values, identifiers, socket protocol, engine checks and error codes | Accepted (refined by 0006, 0007) |
| [0006](0006-order-command-refinements.md) | Order command refinements | Accepted |
| [0007](0007-session-and-control-refinements.md) | Session and control refinements | Accepted |
| [0008](0008-local-only-ci.md) | Local-only CI, no GitHub Actions | Accepted |
