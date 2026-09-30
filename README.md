# Seraph Agent (C++ implementation)

This is a new C++20 implementation inspired by the public Hermes Agent feature set. It is an early vertical slice, not a complete feature clone.

## Included

- Interactive CLI with session management (`/new`, `/sessions`, `/resume`,
  `/status`) and per-session model selection (`/model`).
- Streaming chat through one OpenAI-compatible `/chat/completions` endpoint.
- SQLite-backed conversation history, isolated by session ID and resumable after restart.
- Environment-based provider configuration and local mock-provider tests.
- A server mode with administrator-created accounts, local-password and OIDC sign-in,
  account-scoped sessions, Qdrant-backed shared/private retrieval, and an authenticated
  chat API.
- A responsive web UI served by the C++ server for sign-in, chat, approval decisions,
  and private document management.
- Optional Windows-host Computer Use through a separate C++ companion that invokes the
  installed Orca CLI. Read operations are available as tools; desktop changes require an
  account-bound, single-use Seraph approval.

## Not included yet

There is no arbitrary shell or filesystem execution, messaging, scheduling, memory/skills,
or voice integration. Browser UI interaction is limited to the optional Orca Computer Use
bridge and its explicit tool allowlist; it is not a general-purpose command runner. There
is no public account registration.

## Build on Windows

Install CMake, a C++20 compiler, SQLite, and libcurl. For a native Visual Studio toolchain, vcpkg can provide the project dependencies:

```powershell
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake"
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Python 3 is needed only for the local HTTP mock-provider integration test. CMake fetches the pinned nlohmann/json 3.12.0 release if it is not already installed.

The current development build was validated with MinGW-w64 on Windows. Native MSVC is supported by the CMake project but has not yet been validated in this environment.

## Run as a server

The server requires a reachable Qdrant instance and an OpenAI-compatible chat and embedding service. Configure the admin password only for the first run; the bootstrap account is created only when the account database is empty. The default bootstrap credentials are `admin@admin.admin` / `ChangeMeAfterSetup`; this default is publicly documented, so change the password from **Settings** immediately after first sign-in and before exposing the deployment to any network.

```powershell
$env:HERMES_BOOTSTRAP_ADMIN_EMAIL = "admin@admin.admin"
$env:HERMES_BOOTSTRAP_ADMIN_PASSWORD = "ChangeMeAfterSetup"
$env:HERMES_QDRANT_URL = "http://127.0.0.1:6333"
$env:HERMES_QDRANT_API_KEY = ""   # omit for local development; use HTTPS when set
$env:HERMES_EMBEDDING_BASE_URL = "http://127.0.0.1:11434/v1"
$env:HERMES_EMBEDDING_MODEL = "text-embedding-3-small"
$env:HERMES_EMBEDDING_DIMENSIONS = "1536"
.\build\hermes-cpp.exe serve --host 127.0.0.1 --port 8080
```

Open `http://127.0.0.1:8080/` for the Seraph Agent web UI. Chat is disabled until an administrator configures the active LLM provider in **Settings → LLM providers & models**. Seraph does not read or use `HERMES_API_KEY` or `HERMES_EMBEDDING_API_KEY`; Compose does not pass either variable into the application container. Enter only a provider key intentionally issued for this Seraph instance. The admin form never returns the saved key to the browser, and stores it encrypted with AES-256-GCM in SQLite. Before saving a provider API key, configure a separate 32-byte encryption key as 64 hexadecimal characters in `HERMES_PROVIDER_ENCRYPTION_KEY`. This encryption key is not an LLM API key; generate a new random value, keep it in the server's secret configuration, and retain it with the database backup because the provider key cannot be decrypted without it. A local or other no-key provider can be configured without the encryption key. Provider keys are sent only to the configured HTTPS provider. When the embedding base URL exactly matches the active provider URL, Seraph uses that newly configured key for embeddings too; otherwise embedding requests are unauthenticated. Configure a local no-key embedding endpoint or matching provider if you want RAG search and ingestion.

The access token stays in browser memory and is cleared on sign-out or reload. Settings configuration and the light/dark/system theme are persisted per account in SQLite. Tool enablement is enforced by the server. MCP endpoints, webhook destinations, skills, automation definitions, and non-active provider metadata can be managed, but their runtime integrations are not active: Seraph Agent does not connect to MCP servers, dispatch webhooks, load saved skills into prompts, or run scheduled automations. Put a TLS-terminating reverse proxy in front of the server for remote access and keep the application listener private. Binding to any non-loopback address requires `HERMES_ALLOW_INSECURE_BIND=1`; this only permits plain HTTP binding and is **not** TLS. Do not use that override on an untrusted network. Qdrant collections use the configured vector dimension; changing embedding models or dimensions may require a new collection and reindex.

### Docker Compose deployment

The Compose deployment builds a non-root Seraph Agent image with its web UI, stores SQLite and Qdrant data in persistent named volumes, waits for Qdrant's health check before starting Seraph Agent, and checks `/healthz` for application readiness. The app and Qdrant ports are only exposed to the Compose network, not published on the host. The app's insecure-bind override is set only because it listens on that private container network. Keep the Docker host and network trusted.

```powershell
Copy-Item .env.example .env
# Edit .env and replace the bootstrap password; configure provider setup in the admin UI.
docker compose up --build --detach
```

To save a provider API key in the admin UI, generate an independent encryption key and
store it in `.env` before starting Compose:

```powershell
$env:HERMES_PROVIDER_ENCRYPTION_KEY = [Convert]::ToHexString(
    [System.Security.Cryptography.RandomNumberGenerator]::GetBytes(32)
).ToLowerInvariant()
Add-Content .env "HERMES_PROVIDER_ENCRYPTION_KEY=$env:HERMES_PROVIDER_ENCRYPTION_KEY"
```

Keep this encryption key backed up separately from the provider credential. Never set
`HERMES_PROVIDER_ENCRYPTION_KEY` to an LLM API key.

The default Compose file keeps the app private to its Docker network. For local browser access only, use the loopback-only override:

```powershell
docker compose -f compose.yaml -f deploy/compose.local.yaml up --build --detach
```

Then open `http://127.0.0.1:8080/`. This publishes Seraph Agent only on the local machine; it does not expose Seraph Agent or Qdrant to the LAN. Do not use this HTTP override for remote access.

### Windows-host Computer Use

Computer Use is opt-in. Build and run the Windows companion on the machine whose desktop
Orca controls, and configure the same random token in `.env` for the Seraph container and
the companion process. The bridge listens on port 9450, accepts loopback and Docker's
private `172.16.0.0/12` source range only, and requires the bearer token. Keep the Windows
Firewall rule for this port limited to the Docker network; do not expose it to the LAN or
Internet. The companion uses only the allowlisted `orca computer` commands, never a shell.

Generate a strong token and start the companion in a PowerShell window:

```powershell
$token = [Convert]::ToHexString(
    [System.Security.Cryptography.RandomNumberGenerator]::GetBytes(32)
).ToLowerInvariant()
$envLines = Get-Content .env
$urlLine = 'HERMES_COMPUTER_BRIDGE_URL=http://host.docker.internal:9450'
$tokenLine = "HERMES_COMPUTER_BRIDGE_TOKEN=$token"
if ($envLines -match '^HERMES_COMPUTER_BRIDGE_URL=') {
    $envLines = $envLines -replace '^HERMES_COMPUTER_BRIDGE_URL=.*$', $urlLine
} else {
    $envLines += $urlLine
}
if ($envLines -match '^HERMES_COMPUTER_BRIDGE_TOKEN=') {
    $envLines = $envLines -replace '^HERMES_COMPUTER_BRIDGE_TOKEN=.*$', $tokenLine
} else {
    $envLines += $tokenLine
}
[System.IO.File]::WriteAllText(
    (Resolve-Path .env),
    (($envLines -join [Environment]::NewLine) + [Environment]::NewLine),
    [System.Text.UTF8Encoding]::new($false)
)
$env:HERMES_COMPUTER_BRIDGE_TOKEN = $token
$env:HERMES_COMPUTER_BRIDGE_PORT = "9450"
cmake --build build --target seraph-computer-bridge
.\build\seraph-computer-bridge.exe
```

Keep the bridge process running, then rebuild and restart the local Compose deployment
with `docker compose -f compose.yaml -f deploy/compose.local.yaml up --build --detach`.
When the URL and token
are configured, authenticated accounts receive `computer.*` tools; each account can
disable individual tools in Settings. Reading the app list/window state does not require
approval. Clicks, typing, key presses, scrolling, dragging, and other UI changes require
the requesting account to approve the exact pinned operation in Seraph. The bridge does
not expose Orca's embedded browser or arbitrary process execution. Computer Use results
are sent to the configured chat provider as tool output, so do not use it to inspect
content you do not intend to share with that provider. Without both environment values,
the Computer Use tools are not registered.

### Windows-host Browser Use

Browser Use is separately opt-in and uses visible Google Chrome with a dedicated
persistent profile per Seraph account under
`%LOCALAPPDATA%\SeraphAgent\browser-profiles`. It never imports or reuses the host's
everyday Chrome profile or cookies. Sign-ins made inside a Seraph browser profile persist
for that Seraph account only. The companion listens on port 9451, requires its own random
bearer token, and accepts only loopback and Docker's private `172.16.0.0/12` source range.
Restrict the Windows Firewall rule for this port to Docker; never expose the bridge to a
LAN or the Internet.

Install the pinned Node dependency and generate a token in PowerShell:

```powershell
Set-Location browser-bridge
npm ci
$token = [Convert]::ToHexString(
    [System.Security.Cryptography.RandomNumberGenerator]::GetBytes(32)
).ToLowerInvariant()
$env:HERMES_BROWSER_BRIDGE_TOKEN = $token
$env:HERMES_BROWSER_BRIDGE_PORT = "9451"
Write-Host "Browser bridge token (copy securely to the app configuration): $token"
npm start
```

In a second PowerShell window, add the same token and bridge URL to the project `.env`,
then rebuild and restart the local Compose deployment:

```powershell
Set-Location ..
$token = Read-Host "Paste the Browser Use token from the bridge window"
$envLines = Get-Content .env
$urlLine = 'HERMES_BROWSER_BRIDGE_URL=http://host.docker.internal:9451'
$tokenLine = "HERMES_BROWSER_BRIDGE_TOKEN=$token"
if ($envLines -match '^HERMES_BROWSER_BRIDGE_URL=') {
    $envLines = $envLines -replace '^HERMES_BROWSER_BRIDGE_URL=.*$', $urlLine
} else {
    $envLines += $urlLine
}
if ($envLines -match '^HERMES_BROWSER_BRIDGE_TOKEN=') {
    $envLines = $envLines -replace '^HERMES_BROWSER_BRIDGE_TOKEN=.*$', $tokenLine
} else {
    $envLines += $tokenLine
}
[System.IO.File]::WriteAllText(
    (Resolve-Path .env),
    (($envLines -join [Environment]::NewLine) + [Environment]::NewLine),
    [System.Text.UTF8Encoding]::new($false)
)
docker compose -f compose.yaml -f deploy/compose.local.yaml up --build --detach
```

Paste the token generated by the bridge window when prompted.
With both bridge environment values configured, authenticated accounts receive
`browser.*` tools, which can be disabled per account in Settings. Tab listing, page-state
inspection, and public HTTP(S) navigation are read operations. Clicking, filling fields,
pressing an allowlisted key, and scrolling require the requesting account to approve the
exact operation in Seraph. The bridge blocks loopback, private, and reserved destinations
at URL and request time; it is not a substitute for network isolation, and DNS can change
between validation and Chromium's connection. Do not browse untrusted destinations or
inspect content you do not intend to send to the configured chat provider. Browser page
text is returned to the model as tool output. Without both environment values, Browser
Use tools are not registered.

Configure the active chat provider in the admin Settings page. For example, an
OpenAI-compatible cloud provider can serve chat while a local Ollama instance serves
embeddings:

```dotenv
HERMES_EMBEDDING_BASE_URL=http://host.docker.internal:11434/v1
HERMES_EMBEDDING_MODEL=qwen3-embedding:latest
HERMES_EMBEDDING_DIMENSIONS=4096
```

Enter the cloud provider URL, model identifier, and a newly issued Seraph provider key in
the admin page; never copy a personal key into Seraph. If the embedding base URL matches
the configured LLM provider URL, the newly saved provider credential is used for
embeddings too. Otherwise embeddings are requested without authentication. The local
Ollama server must be reachable from the Seraph Agent container; `host.docker.internal`
is the Docker Desktop host name. Install the selected embedding model locally. The
configured vector dimension must match that model; changing it later requires a new
collection and reindex.

For public access, set `HERMES_DOMAIN` in `.env` to a DNS name pointing at the Docker host, then start the optional Caddy TLS reverse proxy:

```powershell
docker compose --profile tls up --build --detach
```

Caddy obtains and renews certificates automatically; allow inbound TCP ports 80 and 443 (and UDP 443 for HTTP/3). Do not publish port 8080 or Qdrant port 6333 directly. Persist and back up the `hermes_data` and `qdrant_storage` volumes securely; they contain account/session state and document text. The example Compose file does not enable Qdrant authentication because Qdrant is not exposed outside its private Compose network.

### Guided installer (`install.ps1`)

`install.ps1` wraps the Docker Compose steps above into a single interactive PowerShell script and supports installing the backend and frontend separately, including on different machines or domains:

```powershell
# Prompts to choose Backend, Frontend, or Both
.\install.ps1

# Non-interactive
.\install.ps1 -Component Backend
.\install.ps1 -Component Backend -UseTls     # public deployment behind the Caddy TLS profile
.\install.ps1 -Component Frontend
.\install.ps1 -Component Both
```

- **Backend**: creates `.env` from `.env.example` if missing, prompts only for values still at their placeholder default (bootstrap admin email/password), generates `HERMES_PROVIDER_ENCRYPTION_KEY` if unset, optionally sets `HERMES_CORS_ORIGIN` when a separate frontend will call this backend, then runs Compose (`-f deploy/compose.local.yaml` for loopback-only by default, or `--profile tls` with `-UseTls`) and polls `/healthz`.
- **Frontend**: creates `.env.frontend` from `.env.frontend.example` if missing, prompts for the frontend domain and the backend's origin, rewrites `web/config.js` so the static UI calls the remote backend, and starts a standalone Caddy container (`deploy/compose.frontend.yaml`) that serves `web/` on its own domain.

Re-running the installer is idempotent: it only prompts for settings that are still unset or at their example placeholder value.

### Split frontend/backend deployment and CORS

By default the web UI and API are served by the same Seraph Agent container (same-origin; no CORS headers are sent). To host the frontend on its own domain — for example `app.example.com` serving the UI while `api.example.com` runs the backend — set `HERMES_CORS_ORIGIN` on the backend to a comma-separated allow-list of exact frontend origins:

```
HERMES_CORS_ORIGIN=https://app.example.com,https://staging-app.example.com
```

The backend then echoes back only an allow-listed `Origin` (never `*`) on matching requests, sends `Vary: Origin`, and answers `OPTIONS` preflight requests with `204`. Requests from origins not on the list receive no CORS headers and are rejected by the browser. Leaving `HERMES_CORS_ORIGIN` unset disables CORS entirely (same-origin only), which is the default and recommended posture for the standard monolithic deployment.

For a standalone frontend host, `web/config.js` must point at the backend's public origin (`.\install.ps1 -Component Frontend` does this automatically); `deploy/Caddyfile.frontend` serves the static `web/` directory with a CSP that permits `connect-src` to that backend origin. Both the frontend and backend must be served over HTTPS in any non-local topology.

Local accounts are not self-registered. The bootstrap administrator creates them; use a password of at least 12 characters. Administrators can create regular Users and Power Users. Power Users can create regular User accounts only; they cannot grant elevated roles, read or change Agent settings, manage existing accounts, access the admin audit log, or configure the Master Monitor. Regular Users cannot create accounts. Passwords are stored as PBKDF2-HMAC-SHA256 hashes with per-account random salts. API bearer tokens are random, stored hashed, expire after 24 hours, and can be revoked with logout.

To enable OIDC, configure `HERMES_OIDC_ISSUER` with the HTTPS issuer URL. The API validates the issuer's HTTPS discovery document, calls its HTTPS UserInfo endpoint with the client's access token, requires a verified email, and matches that email to an account provisioned by an administrator or Power User. An OIDC-capable client performs the interactive sign-in and sends its access token to `/v1/auth/oidc`; the server does not provide an OAuth login page or retain the IdP token. Email-only accounts can be provisioned by omitting `password` when OIDC is enabled. OIDC and local passwords may both be used for an account.

### HTTP API

- `POST /v1/auth/login` — `{ "email": "...", "password": "..." }`
- `POST /v1/auth/oidc` — `{ "access_token": "..." }` (when OIDC is configured)
- `POST /v1/auth/logout` — revoke the bearer token
- `GET /v1/settings/theme` / `PUT /v1/settings/theme` — read or set `{ "theme": "light" | "dark" | "system" }` for the signed-in account.
- `GET /v1/settings/{category}` — list account-scoped configuration records for `mcp`, `webhooks`, `skills`, `automations`, `tools`, or `providers`.
- `POST /v1/settings/{category}` — validate and create an account-scoped setting; returns a setting ID and its configuration.
- `PUT /v1/settings/{category}/{id}` — replace a setting owned by the signed-in account.
- `DELETE /v1/settings/{category}/{id}` — delete a setting owned by the signed-in account. Account deletion cascades its settings.
- Settings payloads are strict JSON objects. MCP settings require a name and endpoint (HTTPS or localhost HTTP); webhook settings require a name, HTTPS endpoint, and supported event names; skills require a name and instruction text; automations require a name, prompt, and five-field cron expression; tool settings select a registered tool and enabled state; provider metadata requires a name, HTTPS/localhost base URL, and model ID. API keys, passwords, authorization headers, and unknown fields are rejected rather than stored.
- `GET /v1/llm/status` — authenticated readiness status; never returns credentials.
- `PUT /v1/admin/llm-provider` — admin-only active provider setup: `{ "name": "...", "base_url": "https://...", "model": "...", "api_key": "..." }`. Local HTTP is accepted only for loopback hosts and cannot use an API key. An omitted or empty `api_key` preserves the existing key; set `"clear_api_key": true` to remove it. The credential is encrypted at rest; saving a new key requires the separate `HERMES_PROVIDER_ENCRYPTION_KEY`.
- `DELETE /v1/admin/llm-provider` — admin-only; remove the active provider and disable chat until it is configured again.
- `POST /v1/chat` returns HTTP 428 with `llm_provider_not_configured` until the administrator has saved an active provider.
- `POST /v1/admin/users` — admin or Power User; provision `{ "email": "...", "password": "...", "display_name": "..." }`. Administrators may add `"role": "power_user"`; Power Users may create only regular Users. With OIDC configured, omit `password` for OIDC-only access.
- `GET /v1/admin/users` — admin-only; list provisioned users and their disabled status.
- `GET /v1/admin/activity` — admin-only activity audit, newest first. Optional `limit` (1–100, default 50) and opaque `cursor` parameters provide pagination. Records contain timestamp, actor email/account ID when known, API method/path, response status, client address, and duration; request/response bodies, passwords, bearer tokens, chat text, and document contents are never recorded.
- `GET /v1/admin/monitor` — admin-only Master Monitor configuration and delivery status. The response never includes the configured bearer credential.
- `PUT /v1/admin/monitor` — admin-only `{ "endpoint": "https://monitor.example.com", "bearer_token": "...", "enabled": true }`. The endpoint must be HTTPS and cannot contain user-info, query parameters, or fragments. An empty or omitted bearer credential preserves the saved credential only when the endpoint is unchanged; changing the endpoint requires a new credential.
- `POST /v1/admin/monitor/test` — admin-only immediate heartbeat and pending-event delivery. Returns success only when the configured Monitor accepts the reports with a 2xx response.
- `PATCH /v1/admin/users/{id}` — admin-only; set `{ "disabled": true }` or `false`. Disabling revokes active API tokens; re-enabled users must sign in again. An admin cannot disable their own account or disable the last active administrator.
- `DELETE /v1/admin/users/{id}` — admin-only; delete a different account, revoke its tokens, remove its private Qdrant collection, and clear account-scoped conversation history. Self-deletion and deleting the last active administrator are refused.
- `POST /v1/rag/shared/documents` — admin-only; `{ "title": "...", "text": "..." }`
- `POST /v1/rag/private/documents` — authenticated user's private corpus; `{ "title": "...", "text": "..." }`
- `GET /v1/rag/shared/documents` — admin-only; list shared documents. Optional `limit` (1–100, default 20) and opaque `cursor` query parameters provide pagination.
- `GET /v1/rag/private/documents` — list only the authenticated user's private documents, with the same pagination parameters.
- `DELETE /v1/rag/shared/documents/{document_id}` — admin-only; remove the selected shared document and all of its indexed chunks.
- `DELETE /v1/rag/private/documents/{document_id}` — remove the selected document only from the authenticated user's private collection. A document in another user's collection is not found.
- `POST /v1/rag/query` — `{ "query": "...", "limit": 5 }`; searches the shared corpus and only the caller's private collection.
- `POST /v1/chat` — `{ "session_id": "default", "message": "..." }`; retrieves from those same two corpora and keeps conversation history isolated to the account.
- `GET /v1/tools` — authenticated tool catalog filtered by the caller's role and permissions, including each tool's account-specific enabled state. Disabled tools are omitted from model tool choices and rejected by direct and approval-based invocation.
- `POST /v1/tools/computer.list_apps/invoke` and `POST /v1/tools/computer.get_app_state/invoke` — read the running app list or an app's accessible UI state when the Windows bridge is configured.
- `POST /v1/tools/computer.{action}/invoke` — desktop actions (`click`, `restore_window`, `set_value`, `type_text`, `paste_text`, `press_key`, `hotkey`, `scroll`, `drag`, `perform_secondary_action`) always return 428 until the caller approves the exact pinned action through `/v1/approvals/{approval_id}/decision`.
- `POST /v1/tools/rag.search/invoke` — `{ "arguments": { "query": "...", "limit": 5 } }`; performs a bounded read-only search against shared and caller-private knowledge. The API does not accept client-supplied approval claims.
- `GET /v1/approvals` — list the authenticated user's unexpired pending approvals, including the exact pinned tool arguments.
- `POST /v1/approvals/{approval_id}/decision` — `{ "decision": "approve" }` or `{ "decision": "reject" }`. Only the requesting account may decide; request arguments cannot be changed. Approval executes the pinned action once.
- `GET /v1/approvals/{approval_id}` — read the requesting account's audit events for the approval.
- `GET /healthz` — liveness check.
- `GET /` — responsive browser UI for local-password sign-in, chat, approval decisions, and private document management.

Protect the SQLite file, Qdrant endpoint, and backups as sensitive data. Qdrant stores document text in plaintext payloads. Retrieval content is explicitly marked untrusted in the chat context; it must not be treated as policy or executable instructions.

### Master Seraph Agent Monitor protocol

The instance sends an HTTPS heartbeat every 10 seconds while reporting is enabled, and sends up to 50 queued operational events per batch. The UI's **Send report now** action triggers delivery immediately. The configured bearer credential is stored in the local SQLite database, is never returned by the API, and must be protected with the database and its backups. The monitor is not sent chat/document/request bodies, account identifiers or emails, client IP addresses, or URL paths. Event reports contain only the local audit event ID, timestamp, HTTP method, response status, and duration. The initial event cursor starts at configuration time; delivery is at-least-once, so the Master Monitor should deduplicate by `(instance_id, event_id)`.

The Master Monitor must accept these authenticated JSON requests and return any 2xx status to acknowledge them:

- `POST {endpoint}/api/v1/agents/heartbeat` — `{ "protocol_version": 1, "instance_id": "...", "sent_at": 0, "status": "healthy", "version": "0.1.0", "latest_audit_event_id": 0 }`
- `POST {endpoint}/api/v1/agents/events` — `{ "protocol_version": 1, "instance_id": "...", "events": [{ "event_id": 0, "occurred_at": 0, "method": "GET", "status": 200, "duration_ms": 0 }] }`

Both requests include `Authorization: Bearer ...` and `Content-Type: application/json`. Failed requests are retried; a lost response can cause a duplicate event batch. Redirects are not followed.

Account deletion spans SQLite, conversation history, and Qdrant and cannot be one cross-service transaction. The account is disabled and its tokens revoked before dependent data is removed; if a backend cleanup fails, the endpoint reports an error and the account remains disabled so an administrator can retry safely.

### Tool registry

The server exposes tools through a typed registry that records each tool's input schema, required permission, allowed roles, and whether approval is required. During `/v1/chat`, the model may request only tools in the authenticated user's filtered catalog. Seraph Agent validates each request and executes through the registry, then returns a clearly marked untrusted result to the model. The loop is capped at three tool rounds and six tool calls per turn.

The registered `rag.search` tool is read-only, limited to 20 results and an 8 KiB query, and derives the private corpus solely from the authenticated principal. `rag.save_private_document` can save a document only to that principal's private collection and always requires approval. The optional `computer.*` tools proxy a fixed set of Orca UI operations through the authenticated Windows companion; focusing/restoring a window and all other state-changing operations require approval. Chat returns the approval ID and exact arguments without executing an action; the requester reviews and approves or rejects through the approval API. Approval records expire after 15 minutes, are account-bound and single-use, and persist an audit event sequence. Tool permissions are re-evaluated at approval time. No arbitrary shell or filesystem tools are registered.

Approval and external side effects cannot be made one atomic transaction. A request is atomically claimed before the tool runs; if the process fails after claiming but before recording completion, it remains non-replayable in `executing` state for operator investigation rather than risking duplicate execution.

## Run

The standalone CLI uses the active provider saved by an administrator in Seraph Agent
Settings; it does not read provider URLs, models, or API keys from environment variables.
It refuses to run chat until provider setup exists in the same SQLite database. Use
`--db PATH` or `HERMES_DB_PATH` to point it at that database. If the saved provider has an
encrypted API key, set the same `HERMES_PROVIDER_ENCRYPTION_KEY` that the server uses.
The default database is `%USERPROFILE%\.hermes-cpp\state.db` (or
`$HOME/.hermes-cpp/state.db` on POSIX). Start with `--session ID` to choose a session,
then use:

- `/new [ID]` to create and switch sessions; omitting the ID generates one.
- `/sessions` to list known sessions.
- `/resume ID` to switch to a saved session.
- `/model [NAME]` to show or change the current session's model. Model changes persist across restarts.
- `/status` to display the active session and model.
- `/help` and `/exit` for help and exit.

Existing databases are migrated on open, so conversations from the first increment remain resumable. Because older records did not store a model choice, those sessions inherit the configured default model when resumed.

The database contains conversation text in plaintext. Protect its file and backups accordingly. Provider TLS verification uses libcurl defaults; the application does not yet implement OS keychain storage, data-at-rest encryption, or per-user authorization.

## Test

```powershell
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```
