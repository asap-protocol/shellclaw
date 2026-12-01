# Changelog

All notable changes to ShellClaw are documented here. Format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [1.0.2] - 2026-12-01

### Fixed

- The WebChat dashboard restores the paired device's conversation after a reload or gateway restart. The same browser tab keeps unsent drafts and displays assistant replies as text.
- Operators can pair another device while existing devices stay connected.
- The agent keeps conversation history when a summary is empty and completes turns that have no reply text.
- Stored five-field cron schedules with trailing text keep their timing after an upgrade. Jobs stay pending when their delivery channel is offline.
- Users can list, pause, resume, and delete jobs in the dashboard. The dashboard saves settings when `config.toml` ends without a line break.
- Builds on macOS preserve the dashboard's JavaScript.
- The ASAP gateway accepts compressed echo requests from the official SDK. Replies preserve the input values and the request ID.
- The CLI reports failed turns. Reinstalling preserves model settings, and scheduled jobs continue to run with older systemd user services.
- On older Linux kernels with Landlock, the sandbox protects files outside the workspace from truncation. Camera captures keep their full output path.
- Incremental builds report the current release consistently in the CLI, gateway health endpoints, and signed manifest.

### Known issue

For local access, set `host = "127.0.0.1"` under `[gateway]`. On macOS and Ubuntu, `/health` can fail to respond after a restart with `host = "localhost"`.

## [1.0.1] - 2026-10-18

### Fixed
- Provider model ids keep their vendor prefix in config but are resolved per backend: matched prefixes are stripped (case-insensitive) and foreign or malformed ones (`meta-llama/...`, `anthropic/`, `/foo`) skip to the next backend instead of an HTTP 4xx, so the fallback chain runs through to local; a custom OpenAI `endpoint` (e.g. OpenRouter) receives the configured id verbatim.
- WebChat writes are moved off the agent thread: frames are queued and the lws service thread is woken (`lws_cancel_service`), marking writable only from `EVENT_WAIT_CANCELLED`, which stops the poll-set race against a closing socket.
- Sandboxed shell commands no longer inherit the agent environment: the command process keeps only `PATH`, locale (`LANG`, `LC_ALL`, `LC_CTYPE`), `TERM`, `TZ`, and `HOME` (set to the workspace), so a prompt-injected `printenv` cannot read provider API keys or bot tokens. `LD_*`, `CUDA_*`, and proxy variables are dropped before `exec`; see the environment model in `docs/SECURITY.md` (#109).
- The shell command timeout is enforced against a monotonic wall clock on both the sandboxed and the unsandboxed paths, so a command that keeps stdout trickling can no longer outlive `shell_timeout_sec` and hold the agent lock until the output buffer fills (#116).
- Telegram `getUpdates` requests a single update per poll and skips a message without a numeric sender id, so a backlog larger than the 256 KiB read buffer (or a channel/anonymous post) no longer pins the poll offset and stalls the inbox.
- Telegram `sendMessage` delivery is verified from the HTTP status code and the `ok` body field, so an API refusal (HTTP 400/429) is no longer reported as a successful send and acknowledged as delivered.
- Long Telegram and Discord replies are chunked to the platform limits (4096/2000 bytes, UTF-8 boundary-safe) through the shared `channel_send_chunked` helper, so a reply over the cap is delivered as several messages instead of failing the whole send; chunk posts are paced for the ~1 msg/s Telegram chat rate, and a failed mid-reply post logs its chunk index and byte offset.
- Live config reload reaches the Anthropic provider (`provider_anthropic_set_live_config`, guarded like OpenAI), so dashboard/SIGHUP reloads update model and `max_tokens` instead of staying on the config captured at init.
- Parallel tool results are grouped into one `user` message (one `tool_result` block per call, per the Messages API contract), fixing Anthropic 400s on parallel tool calls.
- The local provider re-probes on the next request after an unreachable startup, at most once every 15 seconds, so a down `llama-server` no longer costs synchronous curl probes on every agent turn.
- Dashboard and cron SQLite access is serialized with `agent_lock()` (matching `POST /asap`), including `DELETE /api/sessions/{id}` session deletion, so the lws service thread cannot race `agent_run` / `cron_poll` on the shared `g_db` (`SQLITE_THREADSAFE=0`).
- `interval:` schedules reject intervals that do not fit `now + seconds` and numbers that stop parsing early (`interval:60abc`), instead of wrapping to a past `next_run` that stays due and re-fires forever.
- Cron schedules reject partial numbers instead of silently accepting the numeric prefix: `at:2026-10-08` (would become 2026), comma lists such as `0 9 1,15 * *`, and step syntax are now parse errors.
- Stored recurring jobs whose schedule the stricter parser now rejects no longer disappear silently: on ack they are snoozed to `now + 365d` and the job id and schedule are logged (`shellclaw: cron:`), so the year-long gap is diagnosable.
- Session compaction includes the boundary turn (index `msg_count - max_context_messages`) in the summary window, so the turn at the keep-tail boundary is not deleted without being summarized.
- Session compaction keeps a message that does not fit the 64 KiB summary source, and everything after it, instead of skipping the long line and deleting it anyway.
- Session compaction no longer persists the summarized transcript before the user turn finishes: a failed follow-up provider call leaves the raw stored session unchanged, and when the kept tail already starts with a user turn the summary is folded into that turn so consecutive user roles cannot break the next Anthropic call (supersedes #126).
- Session compaction summarizes a single oversized line as a truncated `[truncated]` stub only against an empty summary source: a later oversized message is deferred whole instead of cut to the sliver the earlier lines left, a pass whose summary would strand it folds the summary into the line so the count keeps shrinking, and the line is finally stubbed against a full 64 KiB source.
- WebChat `ws_send_to` drops a send whose session has no live `wsi` (still returning 0) and `ws_unregister_conn` drops frames still queued for the closing session, so ~64 abandoned replies cannot pin the shared outgoing queue at `MAX_QUEUE` (64) and stall every live client until restart.
- `read_file` reads that do not fit the result buffer now fail with a JSON error instead of returning a clipped prefix, so a later `write_file` cannot persist a silently truncated file.

## [1.0.0] - 2026-09-25

### Fixed
- Cron re-offer waits the full timeout when a due id could not be stored in the 16-slot table, and an ack frees that slot so the next due job can be delivered and then backed off.
- Landlock device grants stay `/dev/null`, `/dev/zero`, `/dev/urandom`, and `/dev/tty` without `IOCTL_DEV`. A failed `landlock_add_rule` fails the ruleset closed.
- Dashboard config save and JSON patch validation use a unique temp plus `fsync`, and the live gateway config pointer is published once under `agent_lock`.
- Shell `workspace_only` walks the first existing ancestor, collapses `..` lexically (without cancelling across a symlink), and scans quoted/embedded paths, `file:` URLs, `$HOME`/`$PWD` (including glued `$IFS`), and bare relative names such as `cat leak`. `strdup` OOM is fail-closed. Encoded-slash cat-and-mouse is frozen; Landlock is the kernel host-FS bound.
- Shell `sandbox_exec` applies a Landlock ruleset to the configured workspace (fail-closed) as the kernel host-FS bound, so symlink and `chr(47)+` host reads cannot skip the string scanner. Mount/network/PID namespaces fail closed (user namespace first when unprivileged). After `CLONE_NEWPID` the isolator forks so the command is PID 1. Isolation failure uses a control pipe, not `sh` exit 122/123. `/dev/null` stays writable under Landlock.
- Default `workspace_path` is `~/.shellclaw/workspace`, and file/shell tools still refuse `auth_tokens.json`, `shellclaw.pid`, `shellclaw.log`, and `.shellclaw` `config.toml` / `memory.db` (including `memory.db-*` sidecars) when a custom workspace contains them. A bare `cat config.toml` after the sandbox `chdir` is blocked, and a symlink at the workspace path is not accepted.
- Dashboard `PUT /api/config` merges JSON fields into `config.toml` and reloads live settings. Indented keys and `[section] # comment` headers are updated in place; a present field with the wrong JSON type returns 400; a saved file whose live reload fails returns 500. Gateway host and port still need a process restart to rebind.
- Unsandboxed `shell` no longer blocks forever in `waitpid` after the output cap fills; leftover children (including background grandchildren) are SIGKILL'd via the command process group, and truncated capture is NUL-terminated (#69).
- `write_file` maps to the intended path instead of the first existing ancestor, so a nested path cannot truncate a workspace file treated as a directory or overwrite a same-named file in a parent (#67). Leaf workspace symlinks (dangling or an in-workspace alias) are rejected (`lstat` + `O_NOFOLLOW`) instead of creating host files outside the workspace (#90).
- `write_file` persists via unique temp (`mkstemp`)+fsync+rename so a failed write cannot wipe an existing workspace file and a sibling `path.tmp` is not truncated (#78).
- Skill create/update persist via unique temp (`mkstemp`)+fsync+rename so a failed write cannot wipe an existing skill file (#77).
- Camera capture fails closed when `workspace_only` is on with an empty `workspace_path`, and rejects leaf symlink outputs (#91, #90).
- Cron job `schedule` and `message` are delivered as full SQLite TEXT instead of truncating to 127/511 bytes (#73).
- Cron jobs are committed (delete/advance) only after successful agent delivery, so a failed `agent_run` cannot drop a reminder (#57).
- Recurring cron jobs search the next run from the following minute with a 366-day window; ack fail-closes unparseable schedules to now+365d so they cannot re-fire every poll (#65).
- Cron `/reset` and `/status` jobs are acked after a successful channel send, matching the agent-run path, so they cannot stay due and re-fire every poll.
- `cron_poll` honors `timeout_ms` before re-offering the same still-due job (process-local; the DB is not mutated) so a failed delivery cannot busy-spin the daemon.
- Cron `schedule` and `message` TEXT is rejected above 32 KiB at create and at read, instead of unbounded `strdup`.
- Discord Gateway RX grows for the trailing NUL so two 64 KiB libwebsockets fragments cannot write one byte past the heap block (typical READY payloads).
- WebChat inbound WS `rx_buffer_size` is `WS_RX_BUFFER_SIZE` (`WS_TEXT_MAX` plus JSON envelope) so dashboard messages are not split across 256-byte RECEIVE callbacks and dropped.
- WebChat WebSocket sends now accept agent replies up to 32 KiB (`WS_TEXT_MAX`, matching `RESPONSE_BUF_SIZE`) instead of silently dropping payloads above 8 KiB. Dest buffers are `WS_TEXT_BUF_SIZE` so a max-length payload keeps its NUL; a too-large frame is logged instead of skipped with `<`.
- Memory injection is skipped when the system prompt already fills its 64 KiB buffer, instead of writing the full `Relevant memories` prefix past the allocation after clamping recall to 0.
- Session JSON that would exceed the 128 KiB cap is refused instead of truncated, so the next parse cannot wipe history. An oversized stored blob is left in place (distinct `SESSION_LOAD_TOO_LARGE`) rather than replaced by a later small turn.
- Multi-round ReAct copies tool results into the in-flight message list so a later round cannot overwrite earlier outputs.
- `memory_init` no longer deletes an existing SQLite DB when `sqlite3_open` fails (permissions or transient I/O).
- Anthropic `content` parse fails closed when growing the text buffer or `tool_use` array cannot `realloc`, instead of copying against an inflated cap.
- HTTP 200 JSON-RPC results with a malformed ASAP envelope no longer double-free the duplicated request id.
- `POST /asap` honors the 1 MiB dynamic body cap instead of 413'ing envelopes above the 64 KiB static `PUT /api/config` buffer.
- Inbound ASAP `mcp.tool_call` and `state.query` now hold `agent_lock()` around tool execute and SQLite `g_db` reads, matching `task.request`.
- Inbound `POST /asap` now wires the process provider and tool table into `asap_ctx`, so `task.request` and `mcp.tool_call` dispatch instead of failing with `server missing cfg or provider`.
- `POST /asap` rejects serialized JSON-RPC larger than the 64 KiB gateway HTTP buffer (HTTP 500 / JSON-RPC `-32603`) instead of truncating the body.

### Added
- Discord helper tests reject null MESSAGE_CREATE payloads, bot authors, empty author ids, and guild messages without bot identity so allowlist/mention gating cannot silently widen.
- Phase 5 documentation suite (`docs/SECURITY.md`, `docs/ASAP.md`, and related guides).
- `CONTRIBUTING.md` with PR workflow and pre-tag `gpio-mockup` ritual.
- Jetson-aware `[hardware]` defaults in `config.example.toml` and `.env.example`.

### Changed
- Discord `MESSAGE_CREATE` routing calls `discord_helpers_route_message_create` so helper allowlist/mention tests cover live gating; empty content, strdup, and queue stay in `discord.c`.
- `main` is the active line. On-device Jetson sign-off is a known pending item, not a merge gate ([`docs/JETSON_SIGNOFF.md`](docs/JETSON_SIGNOFF.md)).
- Gateway `/health` `version` matches `SHELLCLAW_RELEASE_VERSION`.

### Security
- Inbound ASAP response builder no longer double-frees the payload cJSON when a required envelope field cannot be allocated (unauthenticated `POST /asap` `state.query` / `task.cancel`).
- `auth_pair` persists tokens via unique temp (`mkstemp`)+fsync+rename so a failed write cannot wipe `auth_tokens.json` (#71).
- `auth_pair` fails closed when bearer RNG fails (no uninitialized token, no tokens-file write, pairing code kept) (#92).
- Gateway shutdown joins the HTTP thread before `auth_cleanup`, so in-flight `/api/*`, `/pair`, and WebSocket upgrades cannot call `auth_validate_token` / `auth_pair` on a freed `auth_ctx`.
- Gateway listen bind now uses `gateway.host` (`lws` `info.iface`). `host = "127.0.0.1"` is loopback-only. Bind-all forms (`0.0.0.0`, `*`, `::`, `[::]`, empty) require `allow_bind_all`.
- Camera auto-output keeps the exclusive `mkstemp` inode (no unlink + `${tmpl}.jpg` sibling).
- Reject I2C `bus` outside 0–255 at the tool JSON boundary.
- Document that protocol-public `POST /asap` can invoke local tools; production must set `[asap].trusted_senders` before exposing the gateway.

---

**Phase 5: Edge AI Hardware & Release** — Jetson Orin Nano Super primary target.

### Added
- Hardware abstraction: GPIO (libgpiod), I2C scan, camera CLI skeleton with per-board backends and runtime board detection (`/proc/device-tree/compatible`, `SHELLCLAW_BOARD` override).
- Jetson-specific: `tegrastats` GPU metrics parser, 40-pin GPIO snapshot, `/hardware` Web UI and `/api/hardware/*` REST routes (Bearer auth; camera HTTP capture deferred).
- CUDA-accelerated local inference path: `scripts/build_llama_jetson.sh`, `scripts/download_model.sh` (Phi-3-mini Q4_K_M default), systemd units for `llama-server` + `shellclaw`.
- Ed25519 manifest signing (`src/crypto/`, TweetNaCl), JCS canonicalization, strict key file permissions (0600), fail-fast startup on loose keys.
- Board-aware ASAP manifest capabilities (hardware class/model, local model id, GPIO/I2C tools).
- ASAP marketplace registration workflow and static manifest on GitHub Pages ([`docs/ASAP.md`](docs/ASAP.md)).
- Security self-audit: sandbox GPU/Argus blocklist, camera argv-only spawn, gateway hardware auth review ([`docs/SECURITY.md`](docs/SECURITY.md)).
- `make test-sanitize` (AddressSanitizer + UBSan) wired into CI.
- Example skills for v1.0: `assistant`, `edge-briefing`, `server-admin` (sensor/camera skills deferred to v1.2).

### Changed
- README dual-target positioning (Jetson edge-AI + RPi hobbyist) and Phase 7 roadmap for deferred physical-world features.

### Security
- Blocklist Jetson GPU `/dev` nodes and `/tmp/argus_socket` from sandboxed shell.
- `/api/hardware/camera/snapshot` is a v1.2 deferred stub; per-token 1 req/s throttle is not shipped until Phase 7 HTTP capture ([`docs/SECURITY.md`](docs/SECURITY.md)).

### Known pending (not a v1.2 deferral)
- On-device Jetson Orin Nano Super sign-off: GPIO/I2C/`llama-server` smoke, benchmark fill ([`docs/JETSON_SIGNOFF.md`](docs/JETSON_SIGNOFF.md)). Not a merge-to-`main` gate.

### Deferred to v1.2 (Phase 7)
- BME280, BH1750, DHT22 sensor decoders and Web UI sensor panels.
- CSI/USB camera image return path for multimodal LLMs.
- `home-monitor` and `visual-monitor` skills.

---

## [0.4.0]

**Phase 4: Autonomy**

### Added
- Local inference provider (`llama-server` subprocess, CPU profile for dev/RPi prep).
- Provider fallback chain and autonomy dashboard in Web UI.
- Discord channel, systemd install/update scripts, OTA update flow.
- Context tool (geolocation-aware), cron scheduler enhancements.

### Changed
- Gateway routes split; WebSocket Bearer auth via subprotocol `bearer.<token>` (breaking vs early gateway builds).

---

## [0.3.0]

**Phase 3: Protocol**

### Added
- ASAP Protocol client/server, envelope parsing, ULID, registry client.
- `asap_invoke` tool, `/asap` endpoint, `/api/asap/log`.
- Linux sandbox: namespaces + cgroups v2, command allowlist.
- Tavily web search provider, gateway rate limits.

---

## [0.2.0]

**Phase 2: Gateway**

### Added
- Embedded HTTP server and Web UI (libwebsockets).
- WebSocket chat, pairing auth, bearer tokens.
- Cron scheduler, skill hot-reload, ASAP manifest stub endpoint.

---

## [0.1.0]

**Phase 1: Foundation**

### Added
- Core ReAct agent loop, SQLite memory and sessions.
- CLI and Telegram channels; Anthropic and OpenAI providers.
- Shell, file, and web search tools; skill loading from markdown.

[Unreleased]: https://github.com/asap-protocol/shellclaw/compare/v1.0.2...HEAD
[1.0.2]: https://github.com/asap-protocol/shellclaw/compare/v1.0.1...v1.0.2
[1.0.1]: https://github.com/asap-protocol/shellclaw/compare/v1.0.0...v1.0.1
[1.0.0]: https://github.com/asap-protocol/shellclaw/compare/v0.4.0...v1.0.0
[0.4.0]: https://github.com/asap-protocol/shellclaw/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/asap-protocol/shellclaw/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/asap-protocol/shellclaw/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/asap-protocol/shellclaw/releases/tag/v0.1.0
