#requires -Version 5.1
<#
.SYNOPSIS
    Installs Seraph Agent's Backend, Frontend, or both, via Docker Compose.

.DESCRIPTION
    Interactively (or non-interactively via -Component) provisions one of:
      - Backend:  the hermes-cpp API/RAG server + Qdrant, built from this repo
                  using compose.yaml (optionally with the "tls" Caddy profile).
      - Frontend: a standalone static web UI host (Caddy + this repo's web/
                  assets) that talks to a Backend running on another
                  machine/domain over HTTPS, using deploy/compose.frontend.yaml.

    Run this script from the root of the hermes-cpp repository checkout.

.PARAMETER Component
    "Backend", "Frontend", or "Both". If omitted, you are prompted.

.PARAMETER UseTls
    Backend only. If set, also starts the bundled Caddy reverse proxy
    (compose.yaml's "tls" profile) instead of exposing the API on loopback
    only. Requires HERMES_DOMAIN to be set in .env.

.PARAMETER SkipHealthCheck
    Skip waiting for /healthz after starting containers.

.EXAMPLE
    ./install.ps1
    Prompts for which component to install.

.EXAMPLE
    ./install.ps1 -Component Backend
    Installs the Backend (API + RAG store) non-interactively where possible.

.EXAMPLE
    ./install.ps1 -Component Frontend
    Installs a standalone Frontend pointed at a remote Backend.
#>
[CmdletBinding()]
param(
    [ValidateSet("Backend", "Frontend", "Both")]
    [string]$Component,

    [switch]$UseTls,

    [switch]$SkipHealthCheck
)

$ErrorActionPreference = "Stop"
$repoRoot = $PSScriptRoot

function Write-Step {
    param([string]$Message)
    Write-Host ""
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Write-Info {
    param([string]$Message)
    Write-Host "    $Message" -ForegroundColor DarkGray
}

function Assert-DockerAvailable {
    if (-not (Get-Command docker -ErrorAction SilentlyContinue)) {
        throw "Docker was not found on PATH. Install Docker Desktop (or the Docker Engine CLI) first."
    }
    docker compose version *> $null
    if ($LASTEXITCODE -ne 0) {
        throw "'docker compose' is not available. Install/upgrade Docker so the Compose v2 plugin is present."
    }
}

function New-RandomHex {
    param([int]$ByteCount = 32)
    $bytes = New-Object byte[] $ByteCount
    [System.Security.Cryptography.RandomNumberGenerator]::Fill($bytes)
    -join ($bytes | ForEach-Object { $_.ToString("x2") })
}

function New-RandomToken {
    param([int]$ByteCount = 32)
    $bytes = New-Object byte[] $ByteCount
    [System.Security.Cryptography.RandomNumberGenerator]::Fill($bytes)
    [Convert]::ToBase64String($bytes).TrimEnd("=").Replace("+", "-").Replace("/", "_")
}

function Read-RequiredValue {
    param(
        [string]$Prompt,
        [string]$Default = "",
        [switch]$AsSecret
    )
    while ($true) {
        if ($AsSecret) {
            $suffix = if ($Default) { " [press Enter to keep the default]" } else { "" }
            $secure = Read-Host -Prompt "$Prompt$suffix" -AsSecureString
            $value = [System.Runtime.InteropServices.Marshal]::PtrToStringAuto(
                [System.Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure))
            if ([string]::IsNullOrWhiteSpace($value) -and $Default) {
                $value = $Default
            }
        } else {
            $suffix = if ($Default) { " [$Default]" } else { "" }
            $value = Read-Host -Prompt "$Prompt$suffix"
            if ([string]::IsNullOrWhiteSpace($value) -and $Default) {
                $value = $Default
            }
        }
        if (-not [string]::IsNullOrWhiteSpace($value)) {
            return $value
        }
        Write-Host "    A value is required." -ForegroundColor Yellow
    }
}

function Set-DotEnvValue {
    param(
        [string]$Path,
        [string]$Name,
        [string]$Value
    )
    $lines = if (Test-Path $Path) { Get-Content -Path $Path } else { @() }
    $pattern = "^\s*$([regex]::Escape($Name))\s*="
    $found = $false
    $updated = foreach ($line in $lines) {
        if ($line -match $pattern) {
            $found = $true
            "$Name=$Value"
        } else {
            $line
        }
    }
    if (-not $found) {
        $updated = @($updated) + "$Name=$Value"
    }
    Set-Content -Path $Path -Value $updated -Encoding utf8
}

function Get-DotEnvValue {
    param([string]$Path, [string]$Name)
    if (-not (Test-Path $Path)) { return "" }
    $pattern = "^\s*$([regex]::Escape($Name))\s*=(.*)$"
    foreach ($line in Get-Content -Path $Path) {
        if ($line -match $pattern) {
            return $Matches[1].Trim()
        }
    }
    return ""
}

function Wait-ForHealth {
    param([string]$Url, [int]$TimeoutSeconds = 90)
    Write-Info "Waiting for $Url to report healthy (timeout ${TimeoutSeconds}s)..."
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        try {
            $response = Invoke-RestMethod -Uri $Url -TimeoutSec 5
            if ($response.status -eq "ok") {
                Write-Host "    Healthy." -ForegroundColor Green
                return $true
            }
        } catch {
            Start-Sleep -Seconds 2
        }
    }
    Write-Host "    Timed out waiting for a healthy response from $Url." -ForegroundColor Yellow
    return $false
}

function Install-Backend {
    Write-Step "Installing the Seraph Agent Backend (API + RAG store)"
    Assert-DockerAvailable

    $envPath = Join-Path $repoRoot ".env"
    $envExamplePath = Join-Path $repoRoot ".env.example"
    if (-not (Test-Path $envPath)) {
        Write-Info "No .env found; creating one from .env.example."
        Copy-Item -Path $envExamplePath -Destination $envPath
    }

    $defaultAdminEmail = "admin@admin.admin"
    $defaultAdminPassword = "ChangeMeAfterSetup"

    $currentEmail = Get-DotEnvValue -Path $envPath -Name "HERMES_BOOTSTRAP_ADMIN_EMAIL"
    if (-not $currentEmail -or $currentEmail -eq "admin@example.com") {
        $adminEmail = Read-RequiredValue -Prompt "Administrator email" -Default $defaultAdminEmail
        Set-DotEnvValue -Path $envPath -Name "HERMES_BOOTSTRAP_ADMIN_EMAIL" -Value $adminEmail
    }

    $currentPassword = Get-DotEnvValue -Path $envPath -Name "HERMES_BOOTSTRAP_ADMIN_PASSWORD"
    if (-not $currentPassword -or $currentPassword -like "replace-with-*") {
        $adminPassword = Read-RequiredValue -Prompt "Administrator password (12+ characters)" -Default $defaultAdminPassword -AsSecret
        if ($adminPassword.Length -lt 12) {
            throw "The administrator password must be at least 12 characters."
        }
        Set-DotEnvValue -Path $envPath -Name "HERMES_BOOTSTRAP_ADMIN_PASSWORD" -Value $adminPassword
        if ($adminPassword -eq $defaultAdminPassword) {
            Write-Host ""
            Write-Host "    WARNING: using the default administrator password ($defaultAdminPassword)." -ForegroundColor Yellow
            Write-Host "    This default is publicly documented. Sign in and change it immediately" -ForegroundColor Yellow
            Write-Host "    from Settings, before exposing this deployment to any network." -ForegroundColor Yellow
        }
    }

    if (-not (Get-DotEnvValue -Path $envPath -Name "HERMES_PROVIDER_ENCRYPTION_KEY")) {
        Write-Info "Generating HERMES_PROVIDER_ENCRYPTION_KEY (used to encrypt saved LLM provider API keys at rest)."
        Set-DotEnvValue -Path $envPath -Name "HERMES_PROVIDER_ENCRYPTION_KEY" -Value (New-RandomHex -ByteCount 32)
    }

    Write-Host ""
    Write-Host "Reminder: Seraph Agent does not ship with any LLM API keys." -ForegroundColor Yellow
    Write-Host "An administrator must add a provider from Settings after signing in." -ForegroundColor Yellow

    $wantsCors = Read-Host "Will a separately hosted Frontend call this Backend? (y/N)"
    if ($wantsCors -match '^[Yy]') {
        $origin = Read-RequiredValue -Prompt "Frontend origin (e.g. https://app.example.com)"
        Set-DotEnvValue -Path $envPath -Name "HERMES_CORS_ORIGIN" -Value $origin
    }

    Push-Location $repoRoot
    try {
        $composeArgs = @("compose", "--env-file", ".env", "-f", "compose.yaml")
        if ($UseTls) {
            if (-not (Get-DotEnvValue -Path $envPath -Name "HERMES_DOMAIN")) {
                throw "-UseTls requires HERMES_DOMAIN to be set in .env."
            }
            Write-Info "Starting with the bundled Caddy TLS reverse proxy (tls profile)."
            docker @composeArgs --profile tls up --build --detach
        } else {
            Write-Info "Exposing the API on 127.0.0.1:8080 only (deploy/compose.local.yaml)."
            docker @composeArgs -f "deploy/compose.local.yaml" up --build --detach
        }
        if ($LASTEXITCODE -ne 0) {
            throw "docker compose exited with code $LASTEXITCODE"
        }
    } finally {
        Pop-Location
    }

    if (-not $SkipHealthCheck -and -not $UseTls) {
        Wait-ForHealth -Url "http://127.0.0.1:8080/healthz" | Out-Null
    }

    Write-Host ""
    Write-Host "Backend installed." -ForegroundColor Green
    if ($UseTls) {
        Write-Host "Visit https://$(Get-DotEnvValue -Path $envPath -Name 'HERMES_DOMAIN')/ once DNS points at this host."
    } else {
        Write-Host "Visit http://127.0.0.1:8080/ to sign in."
    }
}

function Install-Frontend {
    Write-Step "Installing the Seraph Agent Frontend (standalone web UI)"
    Assert-DockerAvailable

    $envPath = Join-Path $repoRoot ".env.frontend"
    $envExamplePath = Join-Path $repoRoot ".env.frontend.example"
    if (-not (Test-Path $envPath)) {
        Write-Info "No .env.frontend found; creating one from .env.frontend.example."
        Copy-Item -Path $envExamplePath -Destination $envPath
    }

    $frontendDomain = Get-DotEnvValue -Path $envPath -Name "HERMES_FRONTEND_DOMAIN"
    if (-not $frontendDomain -or $frontendDomain -eq "app.example.com") {
        $frontendDomain = Read-RequiredValue -Prompt "Domain this Frontend will be served from"
        Set-DotEnvValue -Path $envPath -Name "HERMES_FRONTEND_DOMAIN" -Value $frontendDomain
    }

    $backendOrigin = Get-DotEnvValue -Path $envPath -Name "HERMES_BACKEND_ORIGIN"
    if (-not $backendOrigin -or $backendOrigin -eq "https://hermes.example.com") {
        $backendOrigin = Read-RequiredValue -Prompt "Backend origin this Frontend should call (e.g. https://hermes.example.com)"
        Set-DotEnvValue -Path $envPath -Name "HERMES_BACKEND_ORIGIN" -Value $backendOrigin
    }

    $configPath = Join-Path $repoRoot "web\config.js"
    Write-Info "Writing web/config.js with apiBaseUrl = $backendOrigin"
    @"
"use strict";
// Generated by install.ps1 -Component Frontend. Points the bundled web UI at
// a Backend hosted on another origin.
window.SERAPH_CONFIG = {
  apiBaseUrl: "$backendOrigin"
};
"@ | Set-Content -Path $configPath -Encoding utf8

    Push-Location $repoRoot
    try {
        docker compose --env-file ".env.frontend" -f "deploy/compose.frontend.yaml" `
            -p "seraph-frontend" up --build --detach
        if ($LASTEXITCODE -ne 0) {
            throw "docker compose exited with code $LASTEXITCODE"
        }
    } finally {
        Pop-Location
    }

    Write-Host ""
    Write-Host "Frontend installed." -ForegroundColor Green
    Write-Host "Visit https://$frontendDomain/ once DNS points at this host."
    Write-Host ""
    Write-Host "Reminder: on the Backend, set HERMES_CORS_ORIGIN to include https://$frontendDomain" -ForegroundColor Yellow
    Write-Host "and restart the Backend so it accepts requests from this Frontend." -ForegroundColor Yellow
}

if (-not $Component) {
    Write-Host "Seraph Agent Installer" -ForegroundColor Cyan
    Write-Host "Which component do you want to install?"
    Write-Host "  1) Backend  - the API server, RAG store, and admin/chat logic"
    Write-Host "  2) Frontend - a standalone web UI that calls a remote Backend"
    Write-Host "  3) Both     - install a Backend and Frontend on this machine"
    $choice = Read-Host "Enter 1, 2, or 3"
    $Component = switch ($choice) {
        "1" { "Backend" }
        "2" { "Frontend" }
        "3" { "Both" }
        default { throw "Unrecognized choice: $choice" }
    }
}

switch ($Component) {
    "Backend" { Install-Backend }
    "Frontend" { Install-Frontend }
    "Both" {
        Install-Backend
        Install-Frontend
    }
}
