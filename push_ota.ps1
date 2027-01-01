# Streams a firmware image to the bridge over TCP port 3233.
# Before running it, publish ON to fridge/cmd/bus_off so the fridge bus is quiet.
# The bridge turns the bus back on by itself after a restart, or after 10 minutes.
#
#   .\push_ota.ps1 -Ip <bridge address> -Bin <path to FridgeMQTT.ino.bin>
param(
  [Parameter(Mandatory)][string]$Ip,
  [Parameter(Mandatory)][string]$Bin,
  [int]$Port = 3233
)
$bytes = [IO.File]::ReadAllBytes((Resolve-Path $Bin).Path)
$len = $bytes.Length
$client = New-Object Net.Sockets.TcpClient
$client.NoDelay = $true
$client.SendTimeout = 180000      # the board can pause for a long time mid-flash
$client.ReceiveTimeout = 180000
$client.Connect($Ip, $Port)
$s = $client.GetStream()
# Header: "FMQO", then the length as 4 bytes, big-endian.
$s.Write([Text.Encoding]::ASCII.GetBytes('FMQO'), 0, 4)
$n = [BitConverter]::GetBytes([uint32]$len); [Array]::Reverse($n)
$s.Write($n, 0, 4)
for ($sent = 0; $sent -lt $len; $sent += $chunk) {
  $chunk = [Math]::Min(1460, $len - $sent)
  $s.Write($bytes, $sent, $chunk)
}
$s.Flush()
$buf = New-Object byte[] 64
try { $r = $s.Read($buf, 0, 64); $reply = [Text.Encoding]::ASCII.GetString($buf, 0, $r).Trim() }
catch { $reply = '(no reply, the board may already have restarted)' }
$client.Close()
"Sent $len bytes. Bridge replied: $reply"
"Check the Firmware Version sensor to confirm the new version is running."
