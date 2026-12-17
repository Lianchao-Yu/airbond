<#
.SYNOPSIS
    Minimal plain-UDP echo/send helper for MultiPath P2.3 (Windows side).
    No protocol header: datagrams are echoed back unchanged. Pairs with
    app/udp_link_test.cpp on the Pi.

.DESCRIPTION
    listen mode: bind one local IP + UDP port, echo every datagram back.
                 Use -Count N to exit after N datagrams (0 = forever).
    send mode:   send -Count datagrams from -BindIp to -PeerIp:-Port and wait
                 for their echo within -Timeout seconds.

    Each mode binds a single IP, so run it once per NIC (Ethernet and WLAN)
    to test both physical links.

.EXAMPLE
    # PC as echo server on the direct Ethernet link
    .\win_udp_link.ps1 -Mode listen -BindIp 10.77.0.2 -Port 9001 -Count 5

.EXAMPLE
    # PC sends to the Pi over Wi-Fi
    .\win_udp_link.ps1 -Mode send -BindIp 10.83.222.238 -PeerIp 10.83.222.164 -Port 9001
#>
[CmdletBinding()]
param(
    [ValidateSet("listen", "send")]
    [string]$Mode = "listen",
    [Parameter(Mandatory = $true)]
    [string]$BindIp,
    [int]$Port = 9001,
    [string]$PeerIp = "",
    [int]$Count = 5,
    [double]$Timeout = 0.5
)

$ErrorActionPreference = "Stop"

if ($Mode -eq "send" -and -not $PeerIp) {
    Write-Error "-PeerIp is required in send mode"
    exit 1
}

$localEp = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Parse($BindIp), $(if ($Mode -eq "listen") { $Port } else { 0 }))
$udp = [System.Net.Sockets.UdpClient]::new($localEp)

if ($Mode -eq "listen") {
    Write-Host "[listen] link bind=$BindIp`:$Port (Count=$Count, 0=forever)"
    $seen = 0
    while ($true) {
        $remote = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Any, 0)
        $data = $udp.Receive([ref]$remote)
        $seen++
        Write-Host "[rx] from $($remote.Address):$($remote.Port) len=$($data.Length)"
        [void]$udp.Send($data, $data.Length, $remote)
        if ($Count -gt 0 -and $seen -ge $Count) { break }
    }
    $udp.Close()
    exit 0
}

# send mode
$udp.Client.ReceiveTimeout = [int]($Timeout * 1000)
$peerEp = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Parse($PeerIp), $Port)
$rtts = New-Object System.Collections.Generic.List[double]
$lost = 0

for ($i = 0; $i -lt $Count; $i++) {
    $msg = [System.Text.Encoding]::ASCII.GetBytes("PING $BindIp $i")
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    [void]$udp.Send($msg, $msg.Length, $peerEp)
    try {
        $remote = [System.Net.IPEndPoint]::new([System.Net.IPAddress]::Any, 0)
        $reply = $udp.Receive([ref]$remote)
        $sw.Stop()
        if ([Convert]::ToBase64String($reply) -eq [Convert]::ToBase64String($msg)) {
            $rtts.Add($sw.Elapsed.TotalMilliseconds)
            continue
        }
        $lost++
    } catch [System.Net.Sockets.SocketException] {
        $lost++
    }
    Start-Sleep -Milliseconds 50
}

$udp.Close()
$avg = if ($rtts.Count -gt 0) { ($rtts | Measure-Object -Average).Average } else { 0 }
Write-Host ("[send] from {0} -> {1}:{2}: {3}/{4} echoed, loss {5:N0}%, avg {6:N2} ms" -f `
    $BindIp, $PeerIp, $Port, $rtts.Count, $Count, (100.0 * $lost / [Math]::Max(1, $Count)), $avg)
if ($lost -gt 0) { exit 1 } else { exit 0 }
