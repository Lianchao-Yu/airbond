<#
.SYNOPSIS
    Open Windows Defender Firewall for the MultiPath P0 path check.

.DESCRIPTION
    pathcheck.py needs two inbound allowances:
      1. UDP <Port>  — so the PC can act as a receiver (--listen)
      2. python.exe  — so probe ACKs sent back by the Pi are not dropped
                       while the PC acts as a sender (--send); the ACK
                       arrives on an ephemeral high port, hence a program rule.

    Run in an elevated PowerShell. -Profile Any also covers the direct
    Ethernet link, which Windows often classifies as a "Public" network.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\win_allow_udp.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\win_allow_udp.ps1 -Port 9100

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File scripts\win_allow_udp.ps1 -Remove
#>
#Requires -RunAsAdministrator
param(
    [int]$Port = 9000,
    [string]$PythonPath = "",
    [switch]$Remove
)

$ErrorActionPreference = "Stop"
$prefix = "MultiPath pathcheck"

if ($Remove) {
    $existing = Get-NetFirewallRule -DisplayName "$prefix*" -ErrorAction SilentlyContinue
    if ($existing) {
        $existing | Remove-NetFirewallRule
        Write-Host "Removed $($existing.Count) rule(s) matching '$prefix*'."
    } else {
        Write-Host "No rules matching '$prefix*' found."
    }
    return
}

# 1) inbound UDP on the probe port (PC as receiver)
$portRule = "$prefix UDP $Port"
if (-not (Get-NetFirewallRule -DisplayName $portRule -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -DisplayName $portRule `
        -Direction Inbound -Action Allow -Protocol UDP -LocalPort $Port -Profile Any | Out-Null
    Write-Host "Added: $portRule (UDP $Port inbound, all profiles)"
} else {
    Write-Host "Exists: $portRule"
}

# 2) inbound UDP for the Python interpreter (PC as sender, ACKs on ephemeral ports)
# Resolve the *real* interpreter path: the Store stub in WindowsApps would not
# match the process that actually owns the socket.
if (-not $PythonPath) {
    foreach ($cand in @(@('python'), @('python3'), @('py', '-3'))) {
        $exe = $cand[0]
        $extra = @()
        if ($cand.Count -gt 1) { $extra = $cand[1..($cand.Count - 1)] }
        $cmd = Get-Command $exe -ErrorAction SilentlyContinue
        if (-not $cmd) { continue }
        try {
            $real = & $cmd.Source @extra -c "import sys;print(sys.executable)" 2>$null
            if ($real -and (Test-Path $real.Trim())) { $PythonPath = $real.Trim(); break }
        } catch { }
    }
}

if ($PythonPath -and (Test-Path $PythonPath)) {
    $progRule = "$prefix python"
    if (-not (Get-NetFirewallRule -DisplayName $progRule -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -DisplayName $progRule `
            -Direction Inbound -Action Allow -Protocol UDP -Program $PythonPath -Profile Any | Out-Null
        Write-Host "Added: $progRule ($PythonPath, UDP inbound, all profiles)"
    } else {
        Write-Host "Exists: $progRule"
    }
} else {
    Write-Warning "python.exe not found; pass -PythonPath C:\Path\To\python.exe if needed."
}

Write-Host ""
Write-Host "Current MultiPath rules:"
Get-NetFirewallRule -DisplayName "$prefix*" |
    Select-Object DisplayName, Enabled, Direction, Action |
    Format-Table -AutoSize
