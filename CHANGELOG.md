# Changelog

[简体中文](CHANGELOG.zh-CN.md)

All notable changes to `flyos-standard` should be documented in this file.

The format follows a simple human-readable release log.

## [Unreleased]

### Fixed

- Align heap block headers and reject allocation size overflow.
- Preserve IPC wait queues across timeout, deletion and priority changes.
- Maintain mutex inheritance across multiple owned locks and wait chains.
- Defer self-deleting task resources until Idle and prevent Tick rotation of blocked or closed tasks.
- Capture event results before clearing flags and retain other waiters in event indexes.
- Validate IPC types before entering critical sections.
- Restore the complete, unmodified Apache-2.0 license text.

### Planned

- Prepare dual-platform publication on GitHub and Gitee.

## [0.1.0] - 2026-05-07

### Added

- Repository README for early adopters and evaluators.
- Apache-2.0 license for commercial-friendly open-source use.
- Contribution, security, roadmap, FAQ, and issue-template documents.
- Kernel onboarding documents and repository guidance.

### Changed

- Reframed the repository around the `flyOS` kernel.
- Removed non-release planning and process artifacts.
- Revised release wording to avoid overstated capability claims.
