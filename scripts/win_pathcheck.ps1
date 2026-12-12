<#
.SYNOPSIS
    Pure PowerShell port of scripts/pathcheck.py — MultiPath P0 dual-path probe.
    No Python required. Wire-compatible with pathcheck.py (same 21-byte header),
    so one side can run this and the other side the Python version.

.DESCRIPTION
    Windows has no SO_BINDTODEVICE, so each link is selected by binding a socket
    to that NIC's local IPv4 address. One socket per link: an ACK that arrives on
    a link's socket proves that path works in both directions.

.PARAMETER Mode
    selftest : verify addresses/subnets, send nothing (default)
    listen   : bind one socket per link on -Port and answer probes
    send     : send probes to -Peer and report RTT/loss per link

.PARAMETER Links
    "1:eth0=10.77.0.2,2:wlan0=10.209.191.23"
    The iface part may be a Windows adapter alias when the address is omitted:
    "1:Ethernet,2:Wi-Fi". Ids are yours; use 1=Ethernet, 2=Wi-Fi to match the Pi.

.PARAMETER Peer
    Receiver addresses: "eth0=10.77.0.1,wlan0=10.209.191.164" (or "1=...,2=...").

.EXAMPLE
    # PC as sender (Pi runs: python3 scripts/pathcheck.py --listen --port 9000)
    .\win_pathcheck.ps1 -Mode send -Port 9000 `
        -Links "1:eth0=10.77.0.2,2:wlan0=10.209.191.23" `
        -Peer  "eth0=10.77.0.1,wlan0=10.209.191.164"

.EXAMPLE
    .\win_pathcheck.ps1 -Mode selftest -Links "1:eth0=10.77.0.2,2:wlan0=10.209.191.23"

.NOTES
    Windows PowerShell 5.1 and PowerShell 7+.
    If a rule blocks inbound UDP, listen mode returns nothing and send mode
    reports "no ACK" even though the Pi sees the probes: run
    scripts\win_allow_udp.ps1 once in an elevated shell.
#>
[CmdletBinding()]
param(
    [ValidateSet("selftest", "listen", "send")]
    [string]$Mode = "selftest",
    [string]$Links = "",
    [string]$Peer = "",
    [int]$Port = 9000,
    [int]$Count = 20,
    [double]$Interval = 0.05,
    [double]$Timeout = 0.5,
    [switch]$ShowEach
)

$ErrorActionPreference = "Stop"
$script:Magic = "MPPATH1"
$script:HdrLen = 21
$script:Failed = 0
$script:HaveNetCmdlets = [bool](Get-Command Get-NetIPAddress -ErrorAction SilentlyContinue)

function Write-Ok   ($m) { Write-Host "  [ OK ] $m" -ForegroundColor Green }
function Write-Bad  ($m) { Write-Host "  [FAIL] $m" -ForegroundColor Red;   $script:Failed++ }
function Write-Warn2($m) { Write-Host "  [WARN] $m" -ForegroundColor Yellow }
function Write-Step ($m) { Write-Host "  [ .. ] $m" -ForegroundColor DarkGray }

# ------------------------------------------------------------ wire format
# magic[7] link_id[1] type[1] seq[4 BE] timestamp[8 opaque]

function ConvertTo-BE32([uint32]$Value) {
    [byte[]]@(
        [byte](($Value -shr 24) -band 0xFF),
        [byte](($Value -shr 16) -band 0xFF),
        [byte](($Value -shr 8)  -band 0xFF),
        [byte]($Value -band 0xFF)
    )
}

function Get-BE32([byte[]]$Buf, [int]$Offset) {
    return [uint32]((([uint32]$Buf[$Offset]     -shl 24) -bor
                     ([uint32]$Buf[$Offset + 1] -shl 16) -bor
                     ([uint32]$Buf[$Offset + 2] -shl 8)  -bor
                      [uint32]$Buf[$Offset + 3]))
}

function New-Packet([byte]$LinkId, [byte]$Type, [uint32]$Seq, [byte[]]$Stamp) {
    $buf = New-Object byte[] $script:HdrLen
    [Text.Encoding]::ASCII.GetBytes($script:Magic).CopyTo($buf, 0)
    $buf[7] = $LinkId
    $buf[8] = $Type
    (ConvertTo-BE32 $Seq).CopyTo($buf, 9)
    $Stamp.CopyTo($buf, 13)
    return , $buf
}

function Read-Packet([byte[]]$Data) {
    if ($null -eq $Data -or $Data.Length -lt $script:HdrLen) { return $null }
    if ([Text.Encoding]::ASCII.GetString($Data, 0, 7) -ne $script:Magic) { return $null }
    return [pscustomobject]@{
        LinkId = [int]$Data[7]
        Type   = [int]$Data[8]
        Seq    = Get-BE32 $Data 9
        Stamp  = [byte[]]($Data[13..20])
    }
}

function Test-SameBytes([byte[]]$A, [byte[]]$B) {
    if ($A.Length -ne $B.Length) { return $false }
    for ($i = 0; $i -lt $A.Length; $i++) { if ($A[$i] -ne $B[$i]) { return $false } }
    return $true
}

# ------------------------------------------------------------ input parsing

function Get-Links([string]$Spec) {
    if (-not $Spec) {
        if (-not $script:HaveNetCmdlets) { throw "no -Links given and Get-NetIPAddress is unavailable" }
        $found = @(Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
                   Where-Object { $_.IPAddress -ne "127.0.0.1" -and $_.InterfaceAlias -ne "Loopback" })
        if (-not $found) { throw "no non-loopback IPv4 address found" }
        Write-Warn2 "no -Links given; assigning ids in discovery order (pass -Links for stable ids)"
        $i = 0
        return @($found | ForEach-Object {
            $i++
            Write-Step ("link {0} = {1} {2}/{3}" -f $i, $_.InterfaceAlias, $_.IPAddress, $_.PrefixLength)
            [pscustomobject]@{ Id = $i; Iface = $_.InterfaceAlias; Addr = $_.IPAddress; Prefix = $_.PrefixLength }
        })
    }
    $out = @()
    foreach ($item in $Spec.Split(",")) {
        $item = $item.Trim()
        if (-not $item) { continue }
        $c = $item.IndexOf(":")
        if ($c -lt 1) { throw "bad -Links entry '$item' (expected <id>:<iface>[=<ip>])" }
        $id = [int]$item.Substring(0, $c)
        $rest = $item.Substring($c + 1)
        $iface = $rest; $addr = $null; $prefix = $null
        $e = $rest.IndexOf("=")
        if ($e -ge 0) {
            $iface = $rest.Substring(0, $e)
            $addr = $rest.Substring($e + 1)
            if ($addr.Contains("/")) {
                $p = $addr.Split("/")
                $addr = $p[0]
                $prefix = [int]$p[1]
            }
        }
        $out += [pscustomobject]@{ Id = $id; Iface = $iface; Addr = $addr; Prefix = $prefix }
    }
    return $out
}

function Get-PeerMap([string]$Spec) {
    $map = @{}
    if (-not $Spec) { return $map }
    foreach ($item in $Spec.Split(",")) {
        $kv = $item.Trim()
        $e = $kv.IndexOf("=")
        if ($e -gt 0) { $map[$kv.Substring(0, $e).Trim()] = $kv.Substring($e + 1).Trim() }
    }
    return $map
}

function Resolve-Link($Link) {
    if ($Link.Addr) { return $Link }
    $found = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
             Where-Object { $_.IPAddress -ne "127.0.0.1" -and $_.InterfaceAlias -eq $Link.Iface } |
             Select-Object -First 1
    if (-not $found) { return [pscustomobject]@{ Id = $Link.Id; Iface = $Link.Iface; Addr = $null; Prefix = $null } }
    return [pscustomobject]@{ Id = $Link.Id; Iface = $Link.Iface; Addr = $found.IPAddress; Prefix = $found.PrefixLength }
}

function Get-PeerFor($PeerMap, $Link) {
    if ($PeerMap.ContainsKey($Link.Iface)) { return $PeerMap[$Link.Iface] }
    if ($PeerMap.ContainsKey("$($Link.Id)")) { return $PeerMap["$($Link.Id)"] }
    return $null
}

function Get-NetworkKey([string]$Ip, [int]$Prefix) {
    $b = [System.Net.IPAddress]::Parse($Ip).GetAddressBytes()
    [uint32]$v = ([uint32]$b[0] -shl 24) -bor ([uint32]$b[1] -shl 16) -bor ([uint32]$b[2] -shl 8) -bor [uint32]$b[3]
    if ($Prefix -le 0)  { [uint32]$mask = 0 }
    elseif ($Prefix -ge 32) { [uint32]$mask = [uint32]::MaxValue }
    else { [uint32]$mask = [uint32]::MaxValue -shl (32 - $Prefix) }
    [uint32]$n = $v -band $mask
    $dotted = "{0}.{1}.{2}.{3}" -f (($n -shr 24) -band 0xFF), (($n -shr 16) -band 0xFF),
                                    (($n -shr 8) -band 0xFF), ($n -band 0xFF)
    return "$dotted/$Prefix"
}

function Get-Percentile($Values, [double]$Q) {
    if (-not $Values -or $Values.Count -eq 0) { return $null }
    $s = @($Values | Sort-Object)
    $i = [int][Math]::Round($Q * ($s.Count - 1))
    if ($i -lt 0) { $i = 0 }
    if ($i -ge $s.Count) { $i = $s.Count - 1 }
    return $s[$i]
}

# ------------------------------------------------------------ modes

function Invoke-Listen($Links, [int]$Port) {
    $clients = @{}
    foreach ($raw in $Links) {
        $link = Resolve-Link $raw
        if (-not $link.Addr) { Write-Bad "link $($link.Id) $($link.Iface): no IPv4 address"; continue }
        try {
            $ep = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Parse($link.Addr), $Port)
            $udp = [System.Net.Sockets.UdpClient]::new()
            $udp.Client.SetSocketOption([System.Net.Sockets.SocketOptionLevel]::Socket,
                                        [System.Net.Sockets.SocketOptionName]::ReuseAddress, $true)
            $udp.Client.Bind($ep)
            $clients[$link.Id] = $udp
            Write-Ok "link $($link.Id) $($link.Iface) listening on $($link.Addr):$Port"
        } catch {
            Write-Bad "bind $($link.Addr):$Port on $($link.Iface): $($_.Exception.Message)"
        }
    }
    if ($clients.Count -eq 0) { return 1 }

    $counts = @{}
    Write-Host "  [ .. ] Ctrl-C to stop"
    try {
        while ($true) {
            foreach ($id in @($clients.Keys)) {
                $udp = $clients[$id]
                if ($udp.Available -le 0) { continue }
                $remote = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Any, 0)
                $data = $udp.Receive([ref]$remote)
                $pkt = Read-Packet $data
                if (-not $pkt) {
                    Write-Warn2 "ignored malformed datagram from $($remote.Address):$($remote.Port)"
                    continue
                }
                if ($pkt.Type -ne 0) { continue }
                if (-not $counts.ContainsKey($pkt.LinkId)) { $counts[$pkt.LinkId] = 0 }
                $counts[$pkt.LinkId]++
                if ($ShowEach) {
                    Write-Ok "probe link $($pkt.LinkId) seq $($pkt.Seq) from $($remote.Address):$($remote.Port)"
                }
                $ack = New-Packet ([byte]$pkt.LinkId) 1 $pkt.Seq $pkt.Stamp
                $udp.Send($ack, $ack.Length, $remote) | Out-Null
            }
            Start-Sleep -Milliseconds 5
        }
    } finally {
        foreach ($u in $clients.Values) { $u.Close() }
        foreach ($id in ($counts.Keys | Sort-Object)) {
            Write-Ok "link $id`: $($counts[$id]) probe(s) received"
        }
    }
}

function Invoke-Send($Links, $PeerMap, [int]$Port, [int]$Count, [double]$Interval, [double]$Timeout) {
    $results = @()
    foreach ($raw in $Links) {
        $link = Resolve-Link $raw
        if (-not $link.Addr) { Write-Bad "link $($link.Id) $($link.Iface): no IPv4 address"; continue }
        $target = Get-PeerFor $PeerMap $link
        if (-not $target) {
            Write-Warn2 "link $($link.Id) $($link.Iface): no -Peer entry, skipped (local $($link.Addr))"
            continue
        }

        try {
            $udp = [System.Net.Sockets.UdpClient]::new()
            $udp.Client.Bind([System.Net.IPEndPoint]::new([System.Net.IPAddress]::Parse($link.Addr), 0))
            $udp.Client.ReceiveTimeout = [int]($Timeout * 1000)
        } catch {
            Write-Bad "link $($link.Id) $($link.Iface): cannot bind $($link.Addr): $($_.Exception.Message)"
            continue
        }
        $peerEp = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Parse($target), $Port)
        $srcPort = $udp.Client.LocalEndPoint.Port
        $rtts = [System.Collections.Generic.List[double]]::new()
        $sent = 0
        $sendError = $null

        for ($seq = 0; $seq -lt $Count; $seq++) {
            $stamp = [BitConverter]::GetBytes([uint64][DateTime]::UtcNow.Ticks)
            $pkt = New-Packet ([byte]$link.Id) 0 ([uint32]$seq) $stamp
            $sw = [System.Diagnostics.Stopwatch]::StartNew()
            try { $udp.Send($pkt, $pkt.Length, $peerEp) | Out-Null; $sent++ }
            catch { $sendError = $_.Exception.Message; break }

            $deadline = $sw.Elapsed.TotalSeconds + $Timeout
            while ($sw.Elapsed.TotalSeconds -lt $deadline) {
                try {
                    $remote = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Any, 0)
                    $data = $udp.Receive([ref]$remote)
                } catch [System.Net.Sockets.SocketException] {
                    break   # ReceiveTimeout: no ACK for this probe
                }
                $ack = Read-Packet $data
                if ($ack -and $ack.Type -eq 1 -and $ack.LinkId -eq $link.Id -and
                    $ack.Seq -eq [uint32]$seq -and (Test-SameBytes $ack.Stamp $stamp)) {
                    $rtts.Add($sw.Elapsed.TotalMilliseconds)
                    break
                }
            }
            if ($seq -lt $Count - 1) { Start-Sleep -Milliseconds ([int]($Interval * 1000)) }
        }
        $udp.Close()

        $loss = if ($sent -gt 0) { 100.0 * ($sent - $rtts.Count) / $sent } else { 0.0 }
        $res = [pscustomobject]@{
            Link = $link.Id; Iface = $link.Iface; Local = "$($link.Addr):$srcPort"; Peer = $target
            Sent = $sent; Recv = $rtts.Count; LossPct = [Math]::Round($loss, 1)
            Min = $null; Avg = $null; P50 = $null; P99 = $null; Max = $null
        }
        if ($rtts.Count -gt 0) {
            $res.Min = [Math]::Round(($rtts | Measure-Object -Minimum).Minimum, 3)
            $res.Avg = [Math]::Round(($rtts | Measure-Object -Average).Average, 3)
            $res.P50 = [Math]::Round((Get-Percentile $rtts 0.50), 3)
            $res.P99 = [Math]::Round((Get-Percentile $rtts 0.99), 3)
            $res.Max = [Math]::Round(($rtts | Measure-Object -Maximum).Maximum, 3)
            $msg = "link {0} {1}: {2}/{3} acked loss {4:N0}% avg {5:N2} ms (src {6}:{7} -> {8}:{9})" -f `
                   $link.Id, $link.Iface, $rtts.Count, $sent, $loss, $res.Avg, $link.Addr, $srcPort, $target, $Port
            Write-Ok $msg
        } elseif ($sendError) {
            $msg = "link {0} {1}: cannot send from {2} - {3}" -f `
                   $link.Id, $link.Iface, $link.Addr, $sendError
            $msg += " (adapter down or its IP changed? re-run ipconfig and update -Links)"
            Write-Bad $msg
        } else {
            $msg = "link {0} {1}: no ACK from {2}:{3} (src {4}:{5}) - wrong peer IP? firewall? AP isolation?" -f `
                   $link.Id, $link.Iface, $target, $Port, $link.Addr, $srcPort
            Write-Bad $msg
        }
        $results += $res
    }

    if ($script:Failed -gt 0) { Write-Host "`n== $($script:Failed) link(s) failed ==" -ForegroundColor Red; return 1 }
    Write-Host "`n== all probed links passed ==" -ForegroundColor Green
    return 0
}

function Invoke-Selftest($Links, $PeerMap) {
    Write-Host "== MultiPath path self-test (no packets sent) =="
    $networks = @()
    foreach ($raw in $Links) {
        $link = Resolve-Link $raw
        Write-Host "`n  link $($link.Id)  $($link.Iface)  $($link.Addr)"
        if (-not $link.Addr) { Write-Bad "no IPv4 address (adapter down / no DHCP lease?)"; continue }

        $owner = $null
        if ($script:HaveNetCmdlets) {
            $owner = Get-NetIPAddress -IPAddress $link.Addr -AddressFamily IPv4 -ErrorAction SilentlyContinue |
                     Select-Object -First 1
            if ($owner) {
                Write-Ok "address $($link.Addr) is on adapter '$($owner.InterfaceAlias)' ($($owner.PrefixLength) bits)"
            } else {
                Write-Bad "address $($link.Addr) does not belong to any local adapter"
            }
        } else {
            Write-Warn2 "Get-NetIPAddress unavailable (non-Windows); skipping adapter ownership check"
        }
        $target = Get-PeerFor $PeerMap $link
        if ($target) { Write-Ok "peer target $target" } else { Write-Warn2 "no -Peer entry for $($link.Iface)" }
        if ($link.Prefix) {
            $networks += [pscustomobject]@{ Iface = $link.Iface; Key = (Get-NetworkKey $link.Addr ([int]$link.Prefix)) }
        } elseif ($owner) {
            $networks += [pscustomobject]@{ Iface = $link.Iface; Key = (Get-NetworkKey $link.Addr $owner.PrefixLength) }
        }
    }
    for ($i = 0; $i -lt $networks.Count; $i++) {
        for ($j = $i + 1; $j -lt $networks.Count; $j++) {
            if ($networks[$i].Key -eq $networks[$j].Key) {
                Write-Bad "subnets overlap: $($networks[$i].Iface) and $($networks[$j].Iface) are both $($networks[$i].Key)"
            } else {
                Write-Ok "subnets separate: $($networks[$i].Iface) $($networks[$i].Key) vs $($networks[$j].Iface) $($networks[$j].Key)"
            }
        }
    }
    Write-Host ""
    if ($script:Failed -gt 0) { Write-Host "== selftest: $($script:Failed) problem(s) ==" -ForegroundColor Red; return 1 }
    Write-Host "== selftest passed ==" -ForegroundColor Green
    return 0
}

# ------------------------------------------------------------ entry point

$linkList = Get-Links $Links
$peerMap = Get-PeerMap $Peer

$code = 0
switch ($Mode) {
    "listen"   { $code = Invoke-Listen   $linkList $Port }
    "send"     { $code = Invoke-Send     $linkList $peerMap $Port $Count $Interval $Timeout }
    "selftest" { $code = Invoke-Selftest $linkList $peerMap }
}
exit $code
