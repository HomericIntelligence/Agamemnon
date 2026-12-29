# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/).

## [Unreleased]

## [0.2.0] - 2026-12-18

### Added

- `feat(fleet)`: store HMAS task packets in the co-located PostgreSQL fleet
  database (`hmas_tasks` table), reclassifying a packet as execution state
  rather than a task: no `agamemnon-hmas-task` issue is created or read
  anywhere, packet hydration, imports, claims, and deliveries read and write
  the database, the projects projection follows the canonical work issue a
  packet references, and the import attempt fence on the state branch now
  links a durable record reference (Refs #530).

- `feat(fleet)`: store fleet state in a PostgreSQL database co-located with
  Agamemnon, moving the durable record for pools, workers, sessions,
  executions, build jobs, commands, and events off GitHub issues onto one
  table per record kind keyed by resource id plus generation, with command and
  event projections and conditional database creation fences, launched
  alongside the controller by docker-compose (Refs #530).

- `feat(fleet)`: import an explicitly selected planned GitHub issue from an
  operator registry as a durable Pending implementation leaf, preserving the
  canonical work issue and keeping worker admission separate (Refs #510).

- `feat(fleet)`: admit registered snapshot-bound subordinate build jobs while
  preserving the parent issue writer, with durable run grants, fenced cleanup,
  private loopback log pages, operator configuration, and Python client methods
  with whole-request deadlines and bounded response reads (Refs #508).
  Runtime execution and artifact collection require separate qualification.

- `test(fleet)`: add an executable receiver for actual Telemachy producer bytes,
  with private-broker replay and controlled GitHub failure checks (Refs #504).

- `feat(fleet)`: add GitHub-backed Fleet control, shared canonical task claims,
  private worker attachment, configured Projects projection, and durable JetStream
  epic replay/parent wakeup with explicit single-writer and deployment limits (Refs #504).
- `feat(ci)`: add markdownlint/pixi/justfile/symlink CI jobs + fix lint blockers (#34)
- `feat(nats)`: publish hi.logs.agamemnon.\* structured log events
- `feat(clients/python)`: add agamemnon-client Python package
- `feat(agamemnon)`: complete API surface — all consumer endpoints implemented
- `feat(agamemnon)`: implement in-memory CRUD REST API with nats.c
- `feat(server)`: add C++20 HTTP server skeleton with cpp-httplib and nlohmann-json
- `feat(scaffold)`: initial SGSG C++20 scaffold for Agamemnon
- `feat`: add hybrid Conan 2.x packaging for turnkey builds

### Fixed

- `fix(fleet)`: retain confirmed creation attempts before durable epic and generic
  Fleet issue POSTs, preventing duplicate creation after lost responses, empty
  scans and controller restart, and quarantining all Fleet use while an attempt
  remains unresolved or ambiguous (Refs #504).
- `fix(fleet)`: supply controlled import authority to the producer-byte receiver,
  register its separate fixture mode in CTest, align OpenAPI with the HTTPS v2
  artifact profile, and isolate ordinary loopback clients from inherited proxies.

- `fix(fleet)`: return a verified canonical task reference on unique import
  conflicts after complete history validation, preserving legacy identities and
  withholding references for ambiguous, malformed or incomplete history (Refs #510).

- `fix(fleet)`: share bounded GitHub reconciliation and conditional creation
  attempts across research/direct imports, preserve uncertain attempts across
  restart, and reject generic mutations that bypass retained work ownership
  (Refs #510).

- `fix(fleet)`: reject shared provider/tool allocation identities at registration,
  admission and fresh execution authorization, including after restart, while
  preserving historical replay and confirmed cleanup (Refs #508).

- `fix(ci)`: run the private JetStream durability regressions through the standard
  CTest integration gate and provision their pinned broker in the CI image (Refs #504).
- `fix(api)`: include the canonical `X-API-Version` header on Fleet success and
  error responses (Refs #504).
- `fix(ci)`: give the port parsing smoke test explicit local fixture configuration
  so it can exercise parsing with required startup authentication enabled (Refs #504).

- `fix(fleet)`: retain generic Fleet commands and facts in `homeric-myrmidon`,
  derive deduplication IDs from subject and application ID, reject changed-payload
  duplicates, and upgrade existing stream subject coverage without replacing
  operator policy (Refs #504).
- `fix(fleet)`: reject per-subject retention settings that can evict pending
  durable work, with a private JetStream preservation regression (Refs #504).

- `fix(ci)`: upgrade the audit environment's pip security floor and locked
  version to remove PYSEC-2026-3721 from the required scan (Refs #504).

- `fix(ci)`: create empty Conan cache directories before required-job container
  mounts, preserving cold-cache test and build execution (Refs #504).

- `fix(fleet)`: propagate durable-write failures before state changes or dispatch,
  reject ambiguous POST retries and legacy mutations of Fleet-owned work, and
  require correlated inactive-worker cleanup before releasing admission (Refs #504).
- `fix(docs)`: add blank lines around list blocks in CLAUDE.md (MD032) (#87)
- `fix(ci)`: replace gitleaks-action with binary, fix cmake preset, make mypy advisory
- `fix(ci)`: use valid job IDs in \_required.yml (no slashes in keys)
- `fix(clients/python)`: restore isort blank lines between third-party and first-party imports in tests
- `fix(clients/python)`: fix ruff lint and mypy type errors in agamemnon-client
- `fix(store,clang-tidy)`: fix nullptr type error and header filter regex
- `fix(format)`: clang-format store.cpp — wrap long lines within 100-char limit
- `fix(store)`: set completedAt on PATCH and accept agent\_ids snake\_case
- `fix`: add make and conan profile detect to Dockerfile
- `fix(ci)`: read coverage threshold from XML report generated by coverage.sh
- `fix(ci)`: fix coverage — remove main() from library target
- `fix(ci)`: format version.hpp with clang-format
- `fix(ci)`: format test\_main.cpp with clang-format
- `fix(ci)`: run clang-format, add coverage test preset
- `fix(docker)`: run as non-root user
- `fix(agamemnon)`: dispatch tasks to myrmidon queue, fix completion subscription
- `fix(routes)`: add /v1/health alias for Argus exporter compatibility
- `fix(test)`: correct source path in test/CMakeLists.txt

### Changed

- `fix(clients/python)`: require Python 3.11 or newer and AnyIO 4.14.2 or newer
  to address CVE-2026-63374 and current dependency vulnerabilities. The separate
  orchestration package's interpreter requirement is unchanged.
- `feat(build)`: migrate from pixi to uv for the build toolchain (Odysseus ADR-018).
  CMake/Ninja/Conan/gcovr/pre-commit are now uv-managed locked PyPI wheels; the
  C++ compiler and OpenSSL/libcurl/clang-tools come from the system (apt). CI
  jobs swap `prefix-dev/setup-pixi` for `astral-sh/setup-uv` with all required
  check-run names preserved. The nested `agamemnon/` and `clients/python/`
  packages move to uv (`uv.lock`), and the Dockerfile builder pulls uv via a
  pinned `COPY --from` named stage.
- `style`: apply clang-format to hi.logs.\* implementation
- `ci`: merge typecheck steps into lint job (#33)
- `ci(python-client)`: switch CI to pixi and pin dev-dep upper bounds
- `ci(clang-tidy)`: exclude \_deps/ headers and suppress llvmlibc-\* checks
- `ci`: add conan install step to all CI workflows

### Infrastructure

- `release`: add RELEASING.md and pre-release readiness check script (#19)

## [0.1.0] - 2026-05-18

### Added

- Core HMAS 4-layer orchestration (L0-L3) for task delegation and escalation
- REST API surface with pull-based work queue integration
- NATS JetStream integration for task state machine and coordination
- GitHub Issues/Projects as backing store for task state

### Changed

- Consolidated task orchestration logic from ProjectKeystone into Agamemnon

### Fixed

- Initial release
- `docs`: add RELEASING.md with PyPI OIDC trusted publishing setup
- `docs`: add SECURITY.md, CONTRIBUTING.md, CODE\_OF\_CONDUCT.md
- `chore(ci)`: add unified required-checks workflow
- `chore(ci)`: remove claude-review.yml — reviews done via Claude Code CLI
- `chore`: gitignore CMakeUserPresets.json and pixi.lock
- `chore`: add Renovate config for automated dependency updates
- `chore`: initial empty commit
