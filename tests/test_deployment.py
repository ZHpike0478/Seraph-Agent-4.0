from pathlib import Path
import sys


def require(text, expected, source):
    if expected not in text:
        raise RuntimeError(f"{source} is missing deployment requirement: {expected}")


def main():
    root = Path(sys.argv[1])
    compose_path = root / "compose.yaml"
    dockerfile_path = root / "Dockerfile"
    caddy_path = root / "deploy" / "Caddyfile"
    local_compose_path = root / "deploy" / "compose.local.yaml"
    frontend_compose_path = root / "deploy" / "compose.frontend.yaml"
    frontend_caddy_path = root / "deploy" / "Caddyfile.frontend"
    installer_path = root / "install.ps1"
    gitignore_path = root / ".gitignore"
    compose = compose_path.read_text(encoding="utf-8")
    dockerfile = dockerfile_path.read_text(encoding="utf-8")
    caddy = caddy_path.read_text(encoding="utf-8")
    local_compose = local_compose_path.read_text(encoding="utf-8")
    frontend_compose = frontend_compose_path.read_text(encoding="utf-8")
    frontend_caddy = frontend_caddy_path.read_text(encoding="utf-8")
    installer = installer_path.read_text(encoding="utf-8")
    gitignore = gitignore_path.read_text(encoding="utf-8")

    require(compose, "HERMES_BOOTSTRAP_ADMIN_PASSWORD", "compose.yaml")
    require(compose, "condition: service_healthy", "compose.yaml")
    require(compose, "HERMES_DB_PATH: /data/state.db", "compose.yaml")
    require(compose, "qdrant_storage:/qdrant/storage", "compose.yaml")
    require(compose, "hermes_data:/data", "compose.yaml")
    require(compose, "HERMES_ALLOW_INSECURE_BIND: \"1\"", "compose.yaml")
    require(compose, "host.docker.internal:host-gateway", "compose.yaml")
    require(compose, "HERMES_COMPUTER_BRIDGE_TOKEN", "compose.yaml")
    require(compose, "HERMES_BROWSER_BRIDGE_URL", "compose.yaml")
    require(compose, "HERMES_BROWSER_BRIDGE_TOKEN", "compose.yaml")
    require(compose, "HERMES_PROVIDER_ENCRYPTION_KEY", "compose.yaml")
    require(compose, "HERMES_CORS_ORIGIN", "compose.yaml")
    if "HERMES_API_KEY" in compose or "HERMES_EMBEDDING_API_KEY" in compose:
        raise RuntimeError("Compose must not pass environment LLM API keys")
    require(compose, "expose:", "compose.yaml")
    require(dockerfile, "USER hermes", "Dockerfile")
    require(dockerfile, "HEALTHCHECK", "Dockerfile")
    require(dockerfile, "COPY --from=build /src/build/web", "Dockerfile")
    require(caddy, "reverse_proxy hermes:8080", "deploy/Caddyfile")
    require(
        local_compose,
        '"127.0.0.1:8080:8080"',
        "deploy/compose.local.yaml",
    )
    if "0.0.0.0" in local_compose or "6333" in local_compose:
        raise RuntimeError("local browser override must publish only loopback Hermes HTTP")
    require(gitignore, ".env", ".gitignore")
    if "ports:" in compose.split("qdrant:", 1)[1].split("\n  caddy:", 1)[0]:
        raise RuntimeError("Qdrant must not publish a host port by default")

    require(frontend_compose, "HERMES_FRONTEND_DOMAIN", "deploy/compose.frontend.yaml")
    require(frontend_compose, "HERMES_BACKEND_ORIGIN", "deploy/compose.frontend.yaml")
    require(
        frontend_compose,
        "./deploy/Caddyfile.frontend:/etc/caddy/Caddyfile:ro",
        "deploy/compose.frontend.yaml",
    )
    require(frontend_caddy, "file_server", "deploy/Caddyfile.frontend")
    require(frontend_caddy, "{$HERMES_BACKEND_ORIGIN}", "deploy/Caddyfile.frontend")
    require(installer, "-Component", "install.ps1")
    require(installer, "Backend", "install.ps1")
    require(installer, "Frontend", "install.ps1")

    print("Container deployment persistence, health, binding, and TLS proxy contracts passed")


if __name__ == "__main__":
    main()
