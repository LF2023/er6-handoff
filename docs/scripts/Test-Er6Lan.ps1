#requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ipaddress]$HeadUnitIP
)
$ErrorActionPreference = 'Stop'
$bytes = $HeadUnitIP.GetAddressBytes()
$private = $bytes[0] -eq 10 -or ($bytes[0] -eq 172 -and $bytes[1] -in 16..31) -or ($bytes[0] -eq 192 -and $bytes[1] -eq 168)
$loopback = [ipaddress]::IsLoopback($HeadUnitIP)
if ($bytes.Length -ne 4 -or !($private -or $loopback)) {
    throw 'Use the confirmed private IPv4 address of the head unit or IPv4 loopback for a local test.'
}
$ports = [ordered]@{'SSH'=22; 'Telnet'=23; 'HTTP'=80; 'HTTPS'=443; 'ADB TCP'=5555}
$rows = foreach ($entry in $ports.GetEnumerator()) {
    $socket = [Net.Sockets.TcpClient]::new()
    $deadline = [Threading.CancellationTokenSource]::new(1500)
    try {
        $socket.ConnectAsync($HeadUnitIP, $entry.Value, $deadline.Token).AsTask().GetAwaiter().GetResult()
        $state = 'Connected'
    } catch {
        $cause = $_.Exception.GetBaseException()
        $state = if ($cause -is [OperationCanceledException]) { 'TimedOut' }
            elseif ($cause -is [Net.Sockets.SocketException]) { $cause.SocketErrorCode.ToString() }
            else { throw }
    } finally {
        $socket.Dispose()
        $deadline.Dispose()
    }
    [pscustomobject]@{Port=$entry.Value; ConventionalService=$entry.Key; TcpResult=$state}
}
$kind = if ($loopback) { 'loopback' } else { 'specified-device' }
$stamp = [DateTimeOffset]::Now
$report = [ordered]@{Timestamp=$stamp.ToString('o'); Scope=$kind; IPv4=$HeadUnitIP.ToString(); Ports=@($rows)}
$log = Join-Path $PSScriptRoot "../logs/$kind-$($stamp.ToString('yyyyMMdd-HHmmss-fffffff')).json"
$report | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $log -Encoding utf8
$rows
Write-Host "Log: $log"
