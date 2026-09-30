import http.client
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlsplit


def free_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def request_json(base_url, method, path, payload=None, token=None):
    target = urlsplit(base_url)
    connection = http.client.HTTPConnection(target.hostname, target.port, timeout=5)
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    body = None if payload is None else json.dumps(payload)
    connection.request(method, path, body=body, headers=headers)
    response = connection.getresponse()
    encoded = response.read()
    status = response.status
    connection.close()
    return status, json.loads(encoded) if encoded else {}


def stop(process):
    if process is None:
        return
    process.terminate()
    try:
        process.wait(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=5)


def verify_settings_api(base_url, alice_token, bob_token):
    status, _ = request_json(base_url, "GET", "/v1/settings/skills")
    if status != 401:
        raise RuntimeError("settings endpoint accepted an unauthenticated request")

    status, alice_theme = request_json(
        base_url, "GET", "/v1/settings/theme", token=alice_token
    )
    status_bob, bob_theme = request_json(
        base_url, "GET", "/v1/settings/theme", token=bob_token
    )
    if (
        status != 200
        or status_bob != 200
        or alice_theme.get("theme") != "system"
        or bob_theme.get("theme") != "system"
    ):
        raise RuntimeError("new users did not receive their default theme setting")
    status, updated_theme = request_json(
        base_url,
        "PUT",
        "/v1/settings/theme",
        {"theme": "dark"},
        alice_token,
    )
    status_bob, bob_theme = request_json(
        base_url, "GET", "/v1/settings/theme", token=bob_token
    )
    if (
        status != 200
        or updated_theme.get("theme") != "dark"
        or status_bob != 200
        or bob_theme.get("theme") != "system"
    ):
        raise RuntimeError("theme settings were not persisted per account")

    cases = (
        (
            "mcp",
            {"name": "Local MCP", "endpoint": "http://localhost:9000/mcp", "enabled": True},
        ),
        (
            "webhooks",
            {
                "name": "Release events",
                "endpoint": "https://hooks.example.test/agent",
                "events": ["chat.completed"],
                "enabled": True,
            },
        ),
        (
            "skills",
            {"name": "Summarizer", "instructions": "Summarize clearly.", "enabled": True},
        ),
        (
            "automations",
            {
                "name": "Daily summary",
                "prompt": "Summarize daily activity.",
                "schedule": "0 9 * * *",
                "enabled": False,
            },
        ),
        ("tools", {"name": "rag.search", "enabled": False}),
        (
            "providers",
            {
                "name": "Example provider",
                "base_url": "https://api.example.test/v1",
                "model": "example-model",
                "enabled": True,
            },
        ),
    )
    created = {}
    for category, config in cases:
        status, result = request_json(
            base_url,
            "POST",
            f"/v1/settings/{category}",
            config,
            alice_token,
        )
        if status != 201 or result.get("setting", {}).get("config") != config:
            raise RuntimeError(f"could not create {category} setting: {result}")
        created[category] = result["setting"]["id"]

    status, alice_skills = request_json(
        base_url, "GET", "/v1/settings/skills", token=alice_token
    )
    status_bob, bob_skills = request_json(
        base_url, "GET", "/v1/settings/skills", token=bob_token
    )
    if (
        status != 200
        or len(alice_skills.get("settings", [])) != 1
        or status_bob != 200
        or bob_skills.get("settings")
    ):
        raise RuntimeError("settings records were not isolated by account")

    updated_config = {
        "name": "Summarizer",
        "instructions": "Summarize with citations.",
        "enabled": True,
    }
    status, updated = request_json(
        base_url,
        "PUT",
        f"/v1/settings/skills/{created['skills']}",
        updated_config,
        alice_token,
    )
    if status != 200 or updated.get("setting", {}).get("config") != updated_config:
        raise RuntimeError("settings record update failed")

    status, _ = request_json(
        base_url,
        "PUT",
        f"/v1/settings/skills/{created['skills']}",
        updated_config,
        bob_token,
    )
    if status != 404:
        raise RuntimeError("another user could update a private settings record")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/settings/providers",
        {
            "name": "Unsafe credentials",
            "base_url": "https://api.example.test/v1",
            "model": "example-model",
            "api_key": "must-not-be-stored",
        },
        alice_token,
    )
    if status != 400:
        raise RuntimeError("provider setting accepted an unencrypted API key")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/settings/webhooks",
        {
            "name": "Insecure destination",
            "endpoint": "http://hooks.example.test/agent",
            "events": ["chat.completed"],
        },
        alice_token,
    )
    if status != 400:
        raise RuntimeError("webhook setting accepted a non-HTTPS remote endpoint")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/settings/automations",
        {"name": "Invalid schedule", "prompt": "Run", "schedule": "every day"},
        alice_token,
    )
    if status != 400:
        raise RuntimeError("automation setting accepted an invalid cron expression")

    status, alice_tools = request_json(
        base_url, "GET", "/v1/tools", token=alice_token
    )
    status_bob, bob_tools = request_json(
        base_url, "GET", "/v1/tools", token=bob_token
    )
    alice_tool_states = {
        tool["name"]: tool["enabled"] for tool in alice_tools.get("tools", [])
    }
    bob_tool_states = {
        tool["name"]: tool["enabled"] for tool in bob_tools.get("tools", [])
    }
    if status != 200 or alice_tool_states.get("rag.search") is not False:
        raise RuntimeError("per-user tool disablement did not apply to the catalog")
    if status_bob != 200 or bob_tool_states.get("rag.search") is not True:
        raise RuntimeError("tool disablement affected another user")
    status, _ = request_json(
        base_url,
        "POST",
        "/v1/tools/rag.search/invoke",
        {"arguments": {"query": "restricted"}},
        alice_token,
    )
    if status != 403:
        raise RuntimeError("a disabled tool remained directly invokable")

    status, _ = request_json(
        base_url,
        "PUT",
        f"/v1/settings/tools/{created['tools']}",
        {"name": "rag.search", "enabled": True},
        alice_token,
    )
    if status != 200:
        raise RuntimeError("could not restore the tool after its disablement test")

    status, _ = request_json(
        base_url,
        "DELETE",
        f"/v1/settings/automations/{created['automations']}",
        token=alice_token,
    )
    if status != 200:
        raise RuntimeError("settings record deletion failed")


def verify_admin_activity_audit(base_url, admin_token, alice_token):
    status, _ = request_json(base_url, "GET", "/v1/admin/activity")
    if status != 401:
        raise RuntimeError("activity audit endpoint accepted an unauthenticated request")
    status, _ = request_json(
        base_url, "GET", "/v1/admin/activity", token=alice_token
    )
    if status != 403:
        raise RuntimeError("regular user could read the admin activity audit")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/auth/login",
        {
            "email": "troubleshoot@example.test",
            "password": "wrong-password-value-must-not-be-logged",
        },
    )
    if status != 401:
        raise RuntimeError("invalid credentials did not fail before audit test")

    events = []
    cursor = None
    for _ in range(5):
        query = "?limit=100" if cursor is None else f"?limit=100&cursor={cursor}"
        status, page = request_json(
            base_url, "GET", f"/v1/admin/activity{query}", token=admin_token
        )
        if status != 200 or not isinstance(page.get("events"), list):
            raise RuntimeError(f"administrator could not read activity audit: {page}")
        events.extend(page["events"])
        cursor = page.get("next_cursor")
        if cursor is None:
            break
    else:
        raise RuntimeError("activity audit pagination exceeded its safety bound")

    settings_event = next(
        (
            event
            for event in events
            if event["method"] == "POST"
            and event["path"] == "/v1/settings/skills"
            and event["actor_email"] == "alice@example.test"
        ),
        None,
    )
    if (
        settings_event is None
        or settings_event["status"] != 201
        or settings_event["actor_account_id"] != 2
        or settings_event["client_ip"] != "127.0.0.1"
        or settings_event["duration_ms"] < 0
    ):
        raise RuntimeError("activity audit omitted useful request troubleshooting metadata")

    failed_login = next(
        (
            event
            for event in events
            if event["method"] == "POST"
            and event["path"] == "/v1/auth/login"
            and event["actor_email"] == "troubleshoot@example.test"
        ),
        None,
    )
    serialized = json.dumps(events)
    if (
        failed_login is None
        or failed_login["status"] != 401
        or "wrong-password-value-must-not-be-logged" in serialized
        or "Respond with actionable help." in serialized
        or "must-not-be-stored" in serialized
    ):
        raise RuntimeError("audit trail missed login failures or logged sensitive payloads")


def verify_admin_monitor_configuration(base_url, admin_token, alice_token):
    status, _ = request_json(base_url, "GET", "/v1/admin/monitor")
    if status != 401:
        raise RuntimeError("monitor configuration accepted an unauthenticated request")
    status, _ = request_json(
        base_url, "GET", "/v1/admin/monitor", token=alice_token
    )
    if status != 403:
        raise RuntimeError("regular user could read Master Monitor configuration")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "https://monitor.example.test",
            "bearer_token": "monitor-secret-token",
            "enabled": True,
        },
        alice_token,
    )
    if status != 403:
        raise RuntimeError("regular user could configure the Master Monitor")
    status, _ = request_json(
        base_url, "POST", "/v1/admin/monitor/test", token=alice_token
    )
    if status != 403:
        raise RuntimeError("regular user could trigger a Master Monitor report")

    status, empty = request_json(
        base_url, "GET", "/v1/admin/monitor", token=admin_token
    )
    if (
        status != 200
        or empty.get("configuration", {}).get("enabled") is not False
        or "bearer_token" in empty.get("configuration", {})
    ):
        raise RuntimeError("administrator could not safely inspect initial monitor config")
    status, _ = request_json(
        base_url, "POST", "/v1/admin/monitor/test", token=admin_token
    )
    if status != 400:
        raise RuntimeError("disabled Monitor reporting incorrectly claimed a test report")

    credential = "monitor-secret-token"
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {"endpoint": "https://monitor.example.test", "enabled": True},
        admin_token,
    )
    if status != 400:
        raise RuntimeError("initial monitor configuration did not require a credential")
    status, saved = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "https://monitor.example.test/seraph",
            "bearer_token": credential,
            "enabled": False,
        },
        admin_token,
    )
    encoded = json.dumps(saved)
    if (
        status != 200
        or saved.get("configuration", {}).get("enabled") is not False
        or saved.get("configuration", {}).get("credential_configured") is not True
        or credential in encoded
    ):
        raise RuntimeError("monitor credential was not stored without being returned")

    status, loaded = request_json(
        base_url, "GET", "/v1/admin/monitor", token=admin_token
    )
    if status != 200 or credential in json.dumps(loaded):
        raise RuntimeError("monitor configuration read exposed its bearer credential")

    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "https://monitor.example.test/seraph",
            "bearer_token": "",
            "enabled": False,
        },
        admin_token,
    )
    if status != 200:
        raise RuntimeError("blank credential could not preserve saved monitor secret")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {"endpoint": "https://another-monitor.example.test", "enabled": True},
        admin_token,
    )
    if status != 400:
        raise RuntimeError("monitor credential was reused for a different endpoint")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "http://monitor.example.test",
            "bearer_token": credential,
            "enabled": True,
        },
        admin_token,
    )
    if status != 400:
        raise RuntimeError("monitor configuration accepted an insecure HTTP endpoint")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "https://monitor.example.test",
            "bearer_token": credential,
            "enabled": False,
        },
        admin_token,
    )
    if status != 200:
        raise RuntimeError("administrator could not restore valid monitor settings")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/monitor",
        {
            "endpoint": "https://user:password@monitor.example.test",
            "bearer_token": credential,
            "enabled": False,
        },
        admin_token,
    )
    if status != 400:
        raise RuntimeError("monitor endpoint accepted embedded URL credentials")


def verify_llm_provider_setup(base_url, mock_port, admin_token, alice_token, database):
    status, initial = request_json(
        base_url, "GET", "/v1/llm/status", token=alice_token
    )
    if status != 200 or initial.get("configured") is not False:
        raise RuntimeError(f"new server did not require provider setup: {initial}")

    status, gated = request_json(
        base_url,
        "POST",
        "/v1/chat",
        {"session_id": "provider-required", "message": "Should be blocked."},
        alice_token,
    )
    if status != 428 or gated.get("code") != "llm_provider_not_configured":
        raise RuntimeError(
            f"chat was available before provider setup ({status}): {gated}"
        )

    configuration = {
        "name": "Integration-only provider",
        "base_url": "https://provider.example.test/v1",
        "model": "mock-chat-model",
        "api_key": "integration-only-new-key",
    }
    status, _ = request_json(
        base_url, "PUT", "/v1/admin/llm-provider", configuration, alice_token
    )
    if status != 403:
        raise RuntimeError("non-admin user could configure the LLM provider")

    insecure_configuration = dict(configuration)
    insecure_configuration["base_url"] = f"http://127.0.0.1:{mock_port}/v1"
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/admin/llm-provider",
        insecure_configuration,
        admin_token,
    )
    if status != 400:
        raise RuntimeError("provider API key was accepted over unencrypted HTTP")

    status, saved = request_json(
        base_url, "PUT", "/v1/admin/llm-provider", configuration, admin_token
    )
    if (
        status != 200
        or saved.get("configured") is not True
        or saved.get("provider", {}).get("credential_configured") is not True
        or "api_key" in saved.get("provider", {})
        or "integration-only-new-key" in str(saved)
    ):
        raise RuntimeError(f"admin provider setup did not save safely: {saved}")

    status, visible = request_json(
        base_url, "GET", "/v1/llm/status", token=alice_token
    )
    if (
        status != 200
        or visible.get("configured") is not True
        or "integration-only-new-key" in str(visible)
    ):
        raise RuntimeError(f"provider readiness was not shared safely: {visible}")

    with sqlite3.connect(database) as connection:
        row = connection.execute(
            "SELECT encrypted_api_key FROM llm_provider_configuration"
        ).fetchone()
    if row is None or b"integration-only-new-key" in bytes(row[0]):
        raise RuntimeError("provider key was not encrypted at rest")

    preserved_configuration = {
        "name": "Updated integration provider",
        "base_url": "https://provider.example.test/v1",
        "model": "updated-mock-chat-model",
        "api_key": "",
    }
    status, preserved = request_json(
        base_url,
        "PUT",
        "/v1/admin/llm-provider",
        preserved_configuration,
        admin_token,
    )
    if (
        status != 200
        or preserved.get("provider", {}).get("credential_configured") is not True
    ):
        raise RuntimeError("blank API key input did not preserve the saved key")

    configuration.update(
        {
            "base_url": f"http://127.0.0.1:{mock_port}/v1",
            "api_key": "",
            "clear_api_key": True,
        }
    )
    status, local_provider = request_json(
        base_url, "PUT", "/v1/admin/llm-provider", configuration, admin_token
    )
    if (
        status != 200
        or local_provider.get("provider", {}).get("credential_configured") is not False
    ):
        raise RuntimeError(f"admin could not select the local test provider: {local_provider}")


def verify_power_user_permissions(base_url, admin_token, alice_token):
    status, created = request_json(
        base_url,
        "POST",
        "/v1/admin/users",
        {
            "email": "power@example.test",
            "password": "power-user-password-123",
            "display_name": "Power User",
            "role": "power_user",
        },
        admin_token,
    )
    if (
        status != 201
        or created.get("user", {}).get("role") != "power_user"
    ):
        raise RuntimeError(f"administrator could not provision a Power User: {created}")
    status, power_login = request_json(
        base_url,
        "POST",
        "/v1/auth/login",
        {"email": "power@example.test", "password": "power-user-password-123"},
    )
    if status != 200 or power_login.get("user", {}).get("role") != "power_user":
        raise RuntimeError("Power User account could not sign in")
    power_token = power_login["access_token"]

    status, regular_user = request_json(
        base_url,
        "POST",
        "/v1/admin/users",
        {
            "email": "power-created@example.test",
            "password": "power-created-password-123",
            "display_name": "Power Created",
        },
        power_token,
    )
    if status != 201 or regular_user.get("user", {}).get("role") != "user":
        raise RuntimeError("Power User could not create a regular account")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/admin/users",
        {
            "email": "power-escalation@example.test",
            "password": "power-escalation-password",
            "role": "power_user",
        },
        power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could escalate a newly created account")

    status, _ = request_json(
        base_url,
        "POST",
        "/v1/settings/mcp",
        {
            "name": "Unauthorized MCP",
            "endpoint": "https://mcp.example.test",
            "enabled": True,
        },
        power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could change Agent settings")
    status, _ = request_json(
        base_url,
        "PUT",
        "/v1/settings/mcp/1",
        {
            "name": "Unauthorized MCP",
            "endpoint": "https://mcp.example.test",
            "enabled": False,
        },
        power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could update Agent settings")
    status, _ = request_json(
        base_url,
        "DELETE",
        "/v1/settings/mcp/1",
        token=power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could delete Agent settings")
    status, _ = request_json(
        base_url,
        "GET",
        "/v1/admin/monitor",
        token=power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could read administrator Monitor settings")
    status, _ = request_json(
        base_url,
        "GET",
        "/v1/admin/activity",
        token=power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could read the admin activity log")
    status, _ = request_json(
        base_url, "GET", "/v1/admin/users", token=power_token
    )
    if status != 403:
        raise RuntimeError("Power User could list or manage provisioned accounts")
    status, _ = request_json(
        base_url,
        "PATCH",
        "/v1/admin/users/1",
        {"disabled": True},
        power_token,
    )
    if status != 403:
        raise RuntimeError("Power User could modify an existing account")

    status, created_admin = request_json(
        base_url,
        "POST",
        "/v1/admin/users",
        {
            "email": "unauthorized-admin@example.test",
            "password": "unauthorized-admin-password",
            "role": "admin",
        },
        alice_token,
    )
    if status != 403:
        raise RuntimeError("regular user could create an administrator account")


def main():
    executable = Path(sys.argv[1])
    mock_path = Path(__file__).with_name("mock_provider.py")
    with tempfile.TemporaryDirectory(prefix="hermes-server-test-") as temp_dir:
        untrusted_bind_environment = os.environ.copy()
        untrusted_bind_environment.pop("HERMES_ALLOW_INSECURE_BIND", None)
        bind_check = subprocess.run(
            [
                str(executable),
                "serve",
                "--host",
                "0.0.0.0",
                "--port",
                str(free_port()),
                "--db",
                str(Path(temp_dir) / "bind-check.db"),
            ],
            capture_output=True,
            text=True,
            env=untrusted_bind_environment,
            timeout=10,
        )
        if (
            bind_check.returncode == 0
            or "HERMES_ALLOW_INSECURE_BIND=1" not in bind_check.stderr
        ):
            raise RuntimeError("server did not refuse an unapproved non-loopback bind")

        mock_environment = os.environ.copy()
        mock_environment["MOCK_COMPUTER_BRIDGE_TOKEN"] = (
            "mock-computer-bridge-token-32-bytes"
        )
        mock_environment["MOCK_BROWSER_BRIDGE_TOKEN"] = (
            "mock-browser-bridge-token-0123456789abcdef"
        )
        mock = subprocess.Popen(
            [sys.executable, str(mock_path)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=mock_environment,
        )
        server = None
        try:
            mock_port = int(mock.stdout.readline().strip())
            server_port = free_port()
            database = Path(temp_dir) / "server.db"
            environment = os.environ.copy()
            environment.update(
                {
                    "HERMES_QDRANT_URL": f"http://127.0.0.1:{mock_port}",
                    "HERMES_EMBEDDING_BASE_URL": f"http://127.0.0.1:{mock_port}/v1",
                    "HERMES_EMBEDDING_MODEL": "mock-embedding-model",
                    "HERMES_EMBEDDING_DIMENSIONS": "4",
                    "HERMES_API_KEY": "",
                    "HERMES_EMBEDDING_API_KEY": "",
                    "HERMES_PROVIDER_ENCRYPTION_KEY":
                        "0123456789abcdef0123456789abcdef"
                        "0123456789abcdef0123456789abcdef",
                    "HERMES_BOOTSTRAP_ADMIN_EMAIL": "admin@example.test",
                    "HERMES_BOOTSTRAP_ADMIN_PASSWORD": "admin-password-long-123",
                    "HERMES_COMPUTER_BRIDGE_URL": f"http://127.0.0.1:{mock_port}",
                    "HERMES_COMPUTER_BRIDGE_TOKEN": "mock-computer-bridge-token-32-bytes",
                    "MOCK_COMPUTER_BRIDGE_TOKEN": "mock-computer-bridge-token-32-bytes",
                    "HERMES_BROWSER_BRIDGE_URL": f"http://127.0.0.1:{mock_port}",
                    "HERMES_BROWSER_BRIDGE_TOKEN": "mock-browser-bridge-token-0123456789abcdef",
                    "MOCK_BROWSER_BRIDGE_TOKEN": "mock-browser-bridge-token-0123456789abcdef",
                    "HERMES_CORS_ORIGIN": "https://frontend.example.test",
                }
            )
            server = subprocess.Popen(
                [
                    str(executable),
                    "serve",
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(server_port),
                    "--db",
                    str(database),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=environment,
            )
            base_url = f"http://127.0.0.1:{server_port}"
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                if server.poll() is not None:
                    raise RuntimeError(f"server exited: {server.stderr.read()}")
                try:
                    status, health = request_json(base_url, "GET", "/healthz")
                    if status == 200 and health.get("status") == "ok":
                        break
                except OSError:
                    time.sleep(0.1)
            else:
                raise RuntimeError("server did not become ready")

            connection = http.client.HTTPConnection("127.0.0.1", server_port, timeout=5)
            connection.request("GET", "/")
            ui_response = connection.getresponse()
            ui_html = ui_response.read().decode("utf-8")
            ui_headers = dict(ui_response.getheaders())
            connection.close()
            if (
                ui_response.status != 200
                or "text/html" not in ui_headers.get("Content-Type", "")
                or "Seraph Agent" not in ui_html
                or "login-form" not in ui_html
            ):
                raise RuntimeError("server did not serve the Seraph Agent login UI")
            if "default-src 'self'" not in ui_headers.get("Content-Security-Policy", ""):
                raise RuntimeError("web UI did not include a restrictive content security policy")
            for setting in (
                "MCP servers",
                "Webhooks",
                "Skills",
                "Automations",
                "Color theme",
                "Tools",
                "LLM providers &amp; models",
                "llm-provider-form",
                "Activity log",
                "Add accounts",
                "Power User",
                "Master Seraph Agent Monitor",
                "monitor-bearer-token",
                "provider-setup-required",
                "llm-provider-form",
                "Refresh status",
                "Send report now",
                "Configuration API ready",
                "data-settings-items=\"mcp\"",
                "data-settings-items=\"webhooks\"",
                "data-settings-items=\"skills\"",
                "data-settings-items=\"automations\"",
                "data-settings-items=\"tools\"",
            ):
                if setting not in ui_html:
                    raise RuntimeError(f"settings UI is missing section or status: {setting}")
            for path, expected_type in (
                ("/assets/app.js", "javascript"),
                ("/assets/style.css", "text/css"),
            ):
                connection = http.client.HTTPConnection(
                    "127.0.0.1", server_port, timeout=5
                )
                connection.request("GET", path)
                asset_response = connection.getresponse()
                asset_body = asset_response.read().decode("utf-8")
                content_type = asset_response.getheader("Content-Type", "")
                connection.close()
                if (
                    asset_response.status != 200
                    or expected_type not in content_type
                    or not asset_body
                ):
                    raise RuntimeError(f"server did not serve UI asset {path}")

            connection = http.client.HTTPConnection("127.0.0.1", server_port, timeout=5)
            connection.request(
                "GET", "/healthz", headers={"Origin": "https://frontend.example.test"}
            )
            cors_response = connection.getresponse()
            cors_headers = dict(cors_response.getheaders())
            cors_response.read()
            connection.close()
            if cors_headers.get("Access-Control-Allow-Origin") != "https://frontend.example.test":
                raise RuntimeError("server did not echo back an allow-listed CORS origin")
            if "Origin" not in cors_headers.get("Vary", ""):
                raise RuntimeError("CORS response did not vary on Origin")

            connection = http.client.HTTPConnection("127.0.0.1", server_port, timeout=5)
            connection.request(
                "GET", "/healthz", headers={"Origin": "https://not-allowed.example.test"}
            )
            untrusted_cors_response = connection.getresponse()
            untrusted_cors_headers = dict(untrusted_cors_response.getheaders())
            untrusted_cors_response.read()
            connection.close()
            if "Access-Control-Allow-Origin" in untrusted_cors_headers:
                raise RuntimeError("server granted CORS to a non-allow-listed origin")

            connection = http.client.HTTPConnection("127.0.0.1", server_port, timeout=5)
            connection.request(
                "OPTIONS",
                "/v1/rag/query",
                headers={
                    "Origin": "https://frontend.example.test",
                    "Access-Control-Request-Method": "POST",
                    "Access-Control-Request-Headers": "Authorization, Content-Type",
                },
            )
            preflight_response = connection.getresponse()
            preflight_headers = dict(preflight_response.getheaders())
            preflight_status = preflight_response.status
            preflight_response.read()
            connection.close()
            if preflight_status != 204:
                raise RuntimeError("CORS preflight OPTIONS request was not answered with 204")
            if preflight_headers.get("Access-Control-Allow-Origin") != "https://frontend.example.test":
                raise RuntimeError("CORS preflight response did not echo the allow-listed origin")
            if "POST" not in preflight_headers.get("Access-Control-Allow-Methods", ""):
                raise RuntimeError("CORS preflight response did not allow POST")
            if "Authorization" not in preflight_headers.get("Access-Control-Allow-Headers", ""):
                raise RuntimeError("CORS preflight response did not allow the Authorization header")

            status, _ = request_json(base_url, "POST", "/v1/admin/users", {})
            if status != 401:
                raise RuntimeError("admin endpoint accepted an unauthenticated request")
            status, _ = request_json(
                base_url, "POST", "/v1/rag/query", {"query": "private"}
            )
            if status != 401:
                raise RuntimeError("RAG query accepted an unauthenticated request")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/auth/oidc",
                {"access_token": "unused"},
            )
            if status != 503:
                raise RuntimeError("unconfigured OIDC endpoint was not clearly disabled")

            status, admin_login = request_json(
                base_url,
                "POST",
                "/v1/auth/login",
                {
                    "email": "admin@example.test",
                    "password": "admin-password-long-123",
                },
            )
            if status != 200 or admin_login["user"]["role"] != "admin":
                raise RuntimeError(f"bootstrap administrator login failed: {admin_login}")
            admin_token = admin_login["access_token"]

            user_tokens = {}
            user_ids = {"admin@example.test": admin_login["user"]["id"]}
            for email, password in (
                ("alice@example.test", "alice-password-long-123"),
                ("bob@example.test", "bob-password-long-123"),
            ):
                status, created = request_json(
                    base_url,
                    "POST",
                    "/v1/admin/users",
                    {"email": email, "password": password},
                    admin_token,
                )
                if status != 201 or created["user"]["role"] != "user":
                    raise RuntimeError(f"administrator could not provision {email}")
                user_ids[email] = created["user"]["id"]
                status, login = request_json(
                    base_url,
                    "POST",
                    "/v1/auth/login",
                    {"email": email, "password": password},
                )
                if status != 200:
                    raise RuntimeError(f"user login failed for {email}: {login}")
                user_tokens[email] = login["access_token"]

            verify_llm_provider_setup(
                base_url,
                mock_port,
                admin_token,
                user_tokens["alice@example.test"],
                database,
            )
            verify_settings_api(
                base_url,
                user_tokens["alice@example.test"],
                user_tokens["bob@example.test"],
            )
            verify_admin_activity_audit(
                base_url,
                admin_token,
                user_tokens["alice@example.test"],
            )
            verify_admin_monitor_configuration(
                base_url,
                admin_token,
                user_tokens["alice@example.test"],
            )
            verify_power_user_permissions(
                base_url,
                admin_token,
                user_tokens["alice@example.test"],
            )

            status, _ = request_json(
                base_url, "GET", "/v1/admin/users", token=user_tokens["alice@example.test"]
            )
            if status != 403:
                raise RuntimeError("non-admin user could list accounts")

            status, accounts = request_json(
                base_url, "GET", "/v1/admin/users", token=admin_token
            )
            listed_emails = [account["email"] for account in accounts.get("users", [])]
            if status != 200 or not all(
                email in listed_emails
                for email in ("admin@example.test", "alice@example.test", "bob@example.test")
            ):
                raise RuntimeError(f"admin account listing failed: {accounts}")

            status, _ = request_json(
                base_url,
                "POST",
                "/v1/rag/shared/documents",
                {"title": "Shared handbook", "text": "Shared deployment instructions."},
                user_tokens["alice@example.test"],
            )
            if status != 403:
                raise RuntimeError("non-admin user could write to the shared corpus")

            status, shared_document = request_json(
                base_url,
                "POST",
                "/v1/rag/shared/documents",
                {"title": "Shared handbook", "text": "Shared deployment instructions."},
                admin_token,
            )
            if status != 201:
                raise RuntimeError("administrator could not ingest shared RAG content")
            shared_document_id = shared_document["document_id"]

            status, _ = request_json(
                base_url,
                "GET",
                "/v1/rag/shared/documents",
                token=user_tokens["alice@example.test"],
            )
            if status != 403:
                raise RuntimeError("non-admin user could list the shared corpus")
            status, shared_documents = request_json(
                base_url, "GET", "/v1/rag/shared/documents", token=admin_token
            )
            if status != 200 or shared_document_id not in [
                document["document_id"]
                for document in shared_documents.get("documents", [])
            ]:
                raise RuntimeError("admin could not list shared documents")
            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/rag/shared/documents/{shared_document_id}",
                token=user_tokens["alice@example.test"],
            )
            if status != 403:
                raise RuntimeError("non-admin user could delete shared documents")

            document_ids = {}
            for email, text in (
                ("alice@example.test", "Alice private launch notes."),
                ("bob@example.test", "Bob private research notes."),
            ):
                status, created = request_json(
                    base_url,
                    "POST",
                    "/v1/rag/private/documents",
                    {"title": "Private notes", "text": text},
                    user_tokens[email],
                )
                if status != 201:
                    raise RuntimeError(f"private document ingestion failed for {email}")
                document_ids[email] = created["document_id"]
            status, extra_document = request_json(
                base_url,
                "POST",
                "/v1/rag/private/documents",
                {"title": "Alice checklist", "text": "Alice's second private document."},
                user_tokens["alice@example.test"],
            )
            if status != 201:
                raise RuntimeError("second private document ingestion failed")

            status, private_documents = request_json(
                base_url,
                "GET",
                "/v1/rag/private/documents?limit=1",
                token=user_tokens["alice@example.test"],
            )
            alice_documents = private_documents.get("documents", [])
            if status != 200 or document_ids["alice@example.test"] not in [
                document["document_id"] for document in alice_documents
            ]:
                raise RuntimeError(f"private document listing failed: {private_documents}")
            if not private_documents.get("next_cursor"):
                raise RuntimeError("private document listing did not return a page cursor")
            status, second_page = request_json(
                base_url,
                "GET",
                f"/v1/rag/private/documents?limit=1&cursor={private_documents['next_cursor']}",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or extra_document["document_id"] not in [
                document["document_id"] for document in second_page.get("documents", [])
            ]:
                raise RuntimeError("private document cursor did not return the next page")
            if document_ids["bob@example.test"] in [
                document["document_id"] for document in alice_documents
            ]:
                raise RuntimeError("private document listing exposed another user's data")

            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/rag/private/documents/{document_ids['bob@example.test']}",
                token=user_tokens["alice@example.test"],
            )
            if status != 404:
                raise RuntimeError("user deleted another user's private document")

            for email, visible_text, hidden_text in (
                (
                    "alice@example.test",
                    ("Shared deployment instructions.", "Alice private launch notes."),
                    "Bob private research notes.",
                ),
                (
                    "bob@example.test",
                    ("Shared deployment instructions.", "Bob private research notes."),
                    "Alice private launch notes.",
                ),
            ):
                status, results = request_json(
                    base_url,
                    "POST",
                    "/v1/rag/query",
                    {"query": "deployment notes", "limit": 10},
                    user_tokens[email],
                )
                texts = [entry["text"] for entry in results.get("results", [])]
                if status != 200 or any(item not in texts for item in visible_text):
                    raise RuntimeError(f"RAG results missing expected corpus for {email}")
                if hidden_text in texts:
                    raise RuntimeError(f"RAG query leaked another user's private document")

            status, tool_catalog = request_json(
                base_url, "GET", "/v1/tools", token=user_tokens["alice@example.test"]
            )
            if status != 200 or "rag.search" not in [
                tool["name"] for tool in tool_catalog.get("tools", [])
            ]:
                raise RuntimeError(f"authenticated tool listing failed: {tool_catalog}")
            search_tool = next(
                tool for tool in tool_catalog["tools"] if tool["name"] == "rag.search"
            )
            if search_tool["requires_approval"] is not False:
                raise RuntimeError("read-only RAG search unexpectedly requires approval")
            status, computer_catalog = request_json(
                base_url, "GET", "/v1/tools", token=user_tokens["alice@example.test"]
            )
            computer_tools = {
                tool["name"]: tool
                for tool in computer_catalog.get("tools", [])
                if tool["name"].startswith("computer.")
            }
            if (
                status != 200
                or "computer.list_apps" not in computer_tools
                or "computer.get_app_state" not in computer_tools
                or not computer_tools.get("computer.click", {}).get("requires_approval")
            ):
                raise RuntimeError(
                    f"Computer Use tools were not correctly exposed: {computer_catalog}"
                )
            status, browser_catalog = request_json(
                base_url, "GET", "/v1/tools", token=user_tokens["alice@example.test"]
            )
            browser_tools = {
                tool["name"]: tool
                for tool in browser_catalog.get("tools", [])
                if tool["name"].startswith("browser.")
            }
            if (
                status != 200
                or "browser.list_tabs" not in browser_tools
                or "browser.get_page_state" not in browser_tools
                or browser_tools.get("browser.open_url", {}).get("requires_approval")
                or not browser_tools.get("browser.click", {}).get("requires_approval")
                or not browser_tools.get("browser.fill", {}).get("requires_approval")
            ):
                raise RuntimeError(
                    f"Browser Use tools were not correctly exposed: {browser_catalog}"
                )
            status, tabs = request_json(
                base_url,
                "POST",
                "/v1/tools/browser.list_tabs/invoke",
                {"arguments": {}},
                user_tokens["alice@example.test"],
            )
            if status != 200 or len(tabs.get("result", {}).get("tabs", [])) != 1:
                raise RuntimeError(f"browser tab listing failed: {tabs}")
            status, opened_page = request_json(
                base_url,
                "POST",
                "/v1/tools/browser.open_url/invoke",
                {"arguments": {"url": "https://example.test/"}},
                user_tokens["alice@example.test"],
            )
            if (
                status != 200
                or opened_page.get("result", {}).get("title") != "Example"
            ):
                raise RuntimeError(f"browser navigation failed: {opened_page}")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/browser.open_url/invoke",
                {"arguments": {"url": "http://127.0.0.1/"}},
                user_tokens["alice@example.test"],
            )
            if status != 502:
                raise RuntimeError("browser bridge failure was not surfaced")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/browser.click/invoke",
                {"arguments": {"role": "button", "name": "Continue"}},
                user_tokens["alice@example.test"],
            )
            if status != 428:
                raise RuntimeError("browser click bypassed explicit approval")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/browser.click/invoke",
                {
                    "arguments": {"role": "button", "name": "Continue"},
                    "approved": True,
                },
                user_tokens["alice@example.test"],
            )
            if status != 400:
                raise RuntimeError("browser click accepted a client approval claim")
            status, browser_chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {
                    "session_id": "browser-use-chat",
                    "message": "Request a browser click.",
                },
                user_tokens["alice@example.test"],
            )
            if status != 200 or not browser_chat.get("approval_requests"):
                raise RuntimeError("chat did not gate the browser click")
            browser_approval = browser_chat["approval_requests"][0]
            if (
                browser_approval.get("tool") != "browser.click"
                or browser_approval.get("arguments")
                != {"role": "button", "name": "Continue", "exact": True}
            ):
                raise RuntimeError("browser approval was not pinned to its arguments")
            status, browser_clicked = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{browser_approval['approval_id']}/decision",
                {"decision": "approve"},
                user_tokens["alice@example.test"],
            )
            if (
                status != 200
                or browser_clicked.get("status") != "executed"
                or browser_clicked.get("result", {}).get("title") != "Example"
            ):
                raise RuntimeError(
                    f"approved browser action failed: {browser_clicked}"
                )
            inspection_status, browser_state = request_json(
                f"http://127.0.0.1:{mock_port}", "GET", "/__inspection"
            )
            browser_clicks = [
                item for item in browser_state.get("browser_requests", [])
                if item.get("operation") == "click"
            ]
            if (
                inspection_status != 200
                or len(browser_clicks) != 1
                or browser_clicks[0].get("account_id") != str(user_ids["alice@example.test"])
            ):
                raise RuntimeError(
                    "approved browser click did not execute exactly once for its account"
                )
            status, app_result = request_json(
                base_url,
                "POST",
                "/v1/tools/computer.list_apps/invoke",
                {"arguments": {}},
                user_tokens["alice@example.test"],
            )
            if (
                status != 200
                or app_result.get("result", {}).get("result", {}).get("apps")
                != [{"name": "Calculator"}]
            ):
                raise RuntimeError(f"read-only application listing failed: {app_result}")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/computer.click/invoke",
                {"arguments": {"app": "Calculator", "element_index": 3}},
                user_tokens["alice@example.test"],
            )
            if status != 428:
                raise RuntimeError("Computer Use action bypassed explicit approval")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/computer.click/invoke",
                {
                    "arguments": {"app": "Calculator", "element_index": 3},
                    "approved": True,
                },
                user_tokens["alice@example.test"],
            )
            if status != 400:
                raise RuntimeError("Computer Use accepted a client-supplied approval flag")
            status, click_chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {
                    "session_id": "computer-use-chat",
                    "message": "Request a desktop click.",
                },
                user_tokens["alice@example.test"],
            )
            if status != 200 or not click_chat.get("approval_requests"):
                raise RuntimeError("chat did not gate the desktop click for approval")
            click_approval = click_chat["approval_requests"][0]
            if click_approval.get("tool") != "computer.click":
                raise RuntimeError("desktop approval was not pinned to computer.click")
            status, clicked = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{click_approval['approval_id']}/decision",
                {"decision": "approve"},
                user_tokens["alice@example.test"],
            )
            if (
                status != 200
                or clicked.get("status") != "executed"
                or clicked.get("result", {}).get("result", {}).get("verification")
                != "verified"
            ):
                raise RuntimeError(f"approved desktop action failed: {clicked}")
            inspection_status, provider_state = request_json(
                f"http://127.0.0.1:{mock_port}", "GET", "/__inspection"
            )
            executed_actions = [
                item for item in provider_state.get("computer_requests", [])
                if item.get("operation") == "click"
            ]
            if inspection_status != 200 or len(executed_actions) != 1:
                raise RuntimeError(
                    "desktop action did not execute exactly once after approval"
                )
            status, tool_result = request_json(
                base_url,
                "POST",
                "/v1/tools/rag.search/invoke",
                {"arguments": {"query": "deployment notes", "limit": 10}},
                user_tokens["alice@example.test"],
            )
            tool_texts = [
                entry["text"] for entry in tool_result.get("result", {}).get("results", [])
            ]
            if status != 200 or any(
                text not in tool_texts
                for text in (
                    "Shared deployment instructions.",
                    "Alice private launch notes.",
                )
            ):
                raise RuntimeError(f"account-scoped RAG tool failed: {tool_result}")
            if "Bob private research notes." in tool_texts:
                raise RuntimeError("RAG tool returned another user's private data")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/rag.search/invoke",
                {"arguments": {"query": "private"}},
            )
            if status != 401:
                raise RuntimeError("tool invocation accepted an unauthenticated request")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/rag.search/invoke",
                {"arguments": {"query": "private"}, "approved": True},
                user_tokens["alice@example.test"],
            )
            if status != 400:
                raise RuntimeError("client could submit its own tool approval")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/tools/rag.save_private_document/invoke",
                {
                    "arguments": {
                        "title": "Bypass attempt",
                        "text": "Must not save directly.",
                    }
                },
                user_tokens["alice@example.test"],
            )
            if status != 428:
                raise RuntimeError("approval-required tool ran without approval")

            status, approval_chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {
                    "session_id": "approval-chat",
                    "message": "Request private note save.",
                },
                user_tokens["alice@example.test"],
            )
            if status != 200 or not approval_chat.get("approval_requests"):
                raise RuntimeError(
                    f"chat did not return a pending approval request: {approval_chat}"
                )
            pending_approval = approval_chat["approval_requests"][0]
            approval_id = pending_approval["approval_id"]
            if pending_approval["arguments"] != {
                "title": "Approved launch note",
                "text": "Saved only after explicit approval.",
            }:
                raise RuntimeError("pending approval did not expose exact pinned arguments")
            status, pending_list = request_json(
                base_url,
                "GET",
                "/v1/approvals",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or approval_id not in [
                item["approval_id"] for item in pending_list.get("approvals", [])
            ]:
                raise RuntimeError("requester could not list their pending approval")
            status, bob_pending = request_json(
                base_url,
                "GET",
                "/v1/approvals",
                token=user_tokens["bob@example.test"],
            )
            if status != 200 or approval_id in [
                item["approval_id"] for item in bob_pending.get("approvals", [])
            ]:
                raise RuntimeError("pending approval was visible to another account")
            status, _ = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approval_id}/decision",
                {
                    "decision": "approve",
                    "arguments": {"title": "Changed", "text": "Changed"},
                },
                user_tokens["alice@example.test"],
            )
            if status != 400:
                raise RuntimeError("approval endpoint accepted client-supplied arguments")
            status, _ = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approval_id}/decision",
                {"decision": "approve"},
                user_tokens["bob@example.test"],
            )
            if status != 404:
                raise RuntimeError("another account could decide Alice's approval")
            status, denied_decision = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approval_id}/decision",
                {"decision": "reject"},
                user_tokens["alice@example.test"],
            )
            if status != 200 or denied_decision.get("status") != "rejected":
                raise RuntimeError("requester could not reject a pending action")
            status, rejected_documents = request_json(
                base_url,
                "GET",
                "/v1/rag/private/documents",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or any(
                item["title"] == "Approved launch note"
                for item in rejected_documents.get("documents", [])
            ):
                raise RuntimeError("rejected action changed private documents")
            status, rejected_audit = request_json(
                base_url,
                "GET",
                f"/v1/approvals/{approval_id}",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or rejected_audit.get("events") != [
                "requested",
                "rejected",
            ]:
                raise RuntimeError("rejected approval was not audited")
            status, replay = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approval_id}/decision",
                {"decision": "approve"},
                user_tokens["alice@example.test"],
            )
            if status != 409:
                raise RuntimeError(f"rejected approval was replayable: {replay}")

            status, approved_chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {
                    "session_id": "approval-chat",
                    "message": "Request private note save.",
                },
                user_tokens["alice@example.test"],
            )
            if status != 200 or not approved_chat.get("approval_requests"):
                raise RuntimeError("second chat save request was not gated by approval")
            approved_id = approved_chat["approval_requests"][0]["approval_id"]
            status, approved = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approved_id}/decision",
                {"decision": "approve"},
                user_tokens["alice@example.test"],
            )
            if (
                status != 200
                or approved.get("status") != "executed"
                or not approved.get("result", {}).get("document_id")
            ):
                raise RuntimeError(f"approved private-note action did not execute: {approved}")
            status, audit = request_json(
                base_url,
                "GET",
                f"/v1/approvals/{approved_id}",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or audit.get("events") != [
                "requested",
                "approved",
                "executed",
            ]:
                raise RuntimeError(f"approval audit trail was incomplete: {audit}")
            status, replay = request_json(
                base_url,
                "POST",
                f"/v1/approvals/{approved_id}/decision",
                {"decision": "approve"},
                user_tokens["alice@example.test"],
            )
            if status != 409:
                raise RuntimeError(f"executed approval was replayable: {replay}")
            status, documents = request_json(
                base_url,
                "GET",
                "/v1/rag/private/documents",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or not any(
                document["document_id"] == approved["result"]["document_id"]
                for document in documents.get("documents", [])
            ):
                raise RuntimeError("approved tool's document was not saved")

            status, tool_chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {
                    "session_id": "tool-loop",
                    "message": "Use RAG search to find Alice's launch notes.",
                },
                user_tokens["alice@example.test"],
            )
            if status != 200 or tool_chat["message"] != "I found Alice's launch notes.":
                raise RuntimeError(f"model tool-call loop failed: {tool_chat}")
            status, inspection = request_json(
                f"http://127.0.0.1:{mock_port}", "GET", "/__inspection"
            )
            tool_calls = [
                request for request in inspection["chat_requests"]
                if any(
                    message.get("role") == "tool"
                    and message.get("tool_call_id") == "call_rag_search"
                    for message in request.get("messages", [])
                )
            ]
            if not tool_calls:
                raise RuntimeError("tool result was not returned to the model")
            if not any(
                tool["function"]["name"] == "rag.search"
                for tool in tool_calls[0].get("tools", [])
            ):
                raise RuntimeError("model request omitted registered tool definitions")
            first_tool_messages = tool_calls[0]["messages"]
            if (
                first_tool_messages[0].get("role") != "system"
                or "untrusted data" not in first_tool_messages[0].get("content", "")
            ):
                raise RuntimeError("model request omitted untrusted tool-output policy")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {"session_id": "bounded-tools", "message": "Exceed the tool limit."},
                user_tokens["alice@example.test"],
            )
            if status != 502:
                raise RuntimeError("chat accepted a model response over the tool-call limit")

            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/rag/private/documents/{document_ids['alice@example.test']}",
                token=user_tokens["alice@example.test"],
            )
            if status != 200:
                raise RuntimeError("user could not delete their private document")

            status, remaining = request_json(
                base_url,
                "GET",
                "/v1/rag/private/documents",
                token=user_tokens["alice@example.test"],
            )
            if status != 200 or document_ids["alice@example.test"] in [
                document["document_id"] for document in remaining.get("documents", [])
            ]:
                raise RuntimeError("deleted private document remained listable")

            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/rag/shared/documents/{shared_document_id}",
                token=admin_token,
            )
            if status != 200:
                raise RuntimeError("admin could not delete a shared document")
            status, remaining_shared = request_json(
                base_url, "GET", "/v1/rag/shared/documents", token=admin_token
            )
            if status != 200 or shared_document_id in [
                document["document_id"]
                for document in remaining_shared.get("documents", [])
            ]:
                raise RuntimeError("deleted shared document remained listable")

            status, _ = request_json(
                base_url,
                "PATCH",
                f"/v1/admin/users/{user_ids['bob@example.test']}",
                {"disabled": True},
                token=admin_token,
            )
            if status != 200:
                raise RuntimeError("admin could not disable an account")
            status, accounts = request_json(
                base_url, "GET", "/v1/admin/users", token=admin_token
            )
            bob_record = next(
                (account for account in accounts.get("users", [])
                 if account["email"] == "bob@example.test"),
                None,
            )
            if status != 200 or bob_record is None or not bob_record["disabled"]:
                raise RuntimeError("account listing did not report disabled status")
            status, _ = request_json(
                base_url, "POST", "/v1/rag/query", {"query": "notes"},
                user_tokens["bob@example.test"],
            )
            if status != 401:
                raise RuntimeError("disabled account's existing token remained valid")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/auth/login",
                {"email": "bob@example.test", "password": "bob-password-long-123"},
            )
            if status != 401:
                raise RuntimeError("disabled account could still log in")
            status, _ = request_json(
                base_url,
                "PATCH",
                f"/v1/admin/users/{user_ids['bob@example.test']}",
                {"disabled": False},
                token=admin_token,
            )
            if status != 200:
                raise RuntimeError("admin could not re-enable an account")
            status, reenabled_login = request_json(
                base_url,
                "POST",
                "/v1/auth/login",
                {"email": "bob@example.test", "password": "bob-password-long-123"},
            )
            if status != 200:
                raise RuntimeError("re-enabled account could not log in")
            user_tokens["bob@example.test"] = reenabled_login["access_token"]

            first_user_token = user_tokens["alice@example.test"]
            status, chat = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {"session_id": "same-name", "message": "only Alice knows this phrase"},
                first_user_token,
            )
            if status != 200 or chat["message"] != "mock reply":
                raise RuntimeError(f"authenticated RAG chat failed: {chat}")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/chat",
                {"session_id": "same-name", "message": "what was said earlier?"},
                user_tokens["bob@example.test"],
            )
            if status != 200:
                raise RuntimeError("second user's isolated chat request failed")

            status, inspection = request_json(
                f"http://127.0.0.1:{mock_port}",
                "GET",
                "/__inspection",
            )
            if status != 200:
                raise RuntimeError("mock provider inspection failed")
            requests = inspection["chat_requests"]
            second_account_messages = requests[-1]["messages"]
            if any(
                message.get("content") == "only Alice knows this phrase"
                for message in second_account_messages
            ):
                raise RuntimeError("chat history crossed account boundaries")

            status, _ = request_json(
                base_url, "POST", "/v1/auth/logout", {}, first_user_token
            )
            if status != 200:
                raise RuntimeError("logout failed")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/rag/query",
                {"query": "deployment notes"},
                first_user_token,
            )
            if status != 401:
                raise RuntimeError("revoked access token remained valid")

            status, _ = request_json(
                base_url,
                "PATCH",
                f"/v1/admin/users/{user_ids['admin@example.test']}",
                {"disabled": True},
                token=admin_token,
            )
            if status != 409:
                raise RuntimeError("admin could disable their own active account")
            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/admin/users/{user_ids['admin@example.test']}",
                token=admin_token,
            )
            if status != 409:
                raise RuntimeError("admin could delete their own active account")

            status, _ = request_json(
                base_url,
                "DELETE",
                f"/v1/admin/users/{user_ids['bob@example.test']}",
                token=admin_token,
            )
            if status != 200:
                raise RuntimeError("admin could not delete an account")
            status, _ = request_json(
                base_url,
                "POST",
                "/v1/rag/query",
                {"query": "research notes"},
                user_tokens["bob@example.test"],
            )
            if status != 401:
                raise RuntimeError("deleted account's token remained valid")
            status, inspection = request_json(
                f"http://127.0.0.1:{mock_port}", "GET", "/__inspection"
            )
            if (
                status != 200
                or f"knowledge-user-{user_ids['bob@example.test']}"
                in inspection["collections"]
            ):
                raise RuntimeError("deleted account's private Qdrant collection remained")
            connection = sqlite3.connect(database)
            try:
                residual_sessions = connection.execute(
                    "SELECT COUNT(*) FROM sessions WHERE session_id LIKE ?",
                    (f"account-{user_ids['bob@example.test']}-%",),
                ).fetchone()[0]
            finally:
                connection.close()
            if residual_sessions != 0:
                raise RuntimeError("deleted account's conversation sessions remained")
            status, accounts = request_json(
                base_url, "GET", "/v1/admin/users", token=admin_token
            )
            if status != 200 or "bob@example.test" in [
                account["email"] for account in accounts.get("users", [])
            ]:
                raise RuntimeError("deleted account remained in admin listing")
            print(
                "Server account lifecycle, document ownership, RAG isolation, "
                "chat isolation, and token revocation passed"
            )
        finally:
            stop(server)
            stop(mock)


if __name__ == "__main__":
    main()
