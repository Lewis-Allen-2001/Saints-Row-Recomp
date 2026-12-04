# game_icon.ps1 - takes the game's own icon out of default.xex and saves it as a Windows .ico for saintsrow.exe.
#   .\tools\game_icon.ps1 -Xex <game>\default.xex -Out rex\out\icon\saintsrow.ico
#
# Xbox 360 games carry their dashboard icon inside default.xex: the image is AES-encrypted (the file key in the
# security info is decrypted with the retail key) and stored in blocks ("basic" compression). Its resource is an
# XDBF file; the title icon is image 0x8000 (a 64 x 64 PNG), written into the .ico as a 32-bit bitmap.
# Made on each PC from that person's own game, like the keyboard button pictures - never committed.
param(
    [Parameter(Mandatory = $true)][string]$Xex,
    [Parameter(Mandatory = $true)][string]$Out
)
$ErrorActionPreference = "Stop"
# .NET file calls don't follow PowerShell's current folder, so make both paths full paths first.
$Xex = (Resolve-Path -LiteralPath $Xex).ProviderPath
$Out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Out)

function BE16([byte[]]$b, [int]$o) { return [int]$b[$o] * 256 + [int]$b[$o + 1] }
function BE32([byte[]]$b, [int]$o) { return [uint32]([BitConverter]::ToUInt32([byte[]]@($b[$o + 3], $b[$o + 2], $b[$o + 1], $b[$o]), 0)) }
function Decrypt([byte[]]$key, [System.Security.Cryptography.CipherMode]$mode, [byte[]]$data) {
    $aes = [System.Security.Cryptography.Aes]::Create()
    $aes.Mode = $mode
    $aes.Padding = [System.Security.Cryptography.PaddingMode]::None
    $aes.Key = $key
    $aes.IV = New-Object byte[] 16
    $dec = $aes.CreateDecryptor()
    try { return $dec.TransformFinalBlock($data, 0, $data.Length) } finally { $dec.Dispose(); $aes.Dispose() }
}

$d = [IO.File]::ReadAllBytes($Xex)
if ([Text.Encoding]::ASCII.GetString($d, 0, 4) -ne "XEX2") { throw "not an Xbox 360 executable: $Xex" }
$peOffset = [int](BE32 $d 8)
$security = [int](BE32 $d 16)
$headerCount = [int](BE32 $d 20)
$formatInfo = -1; $resourceInfo = -1
for ($i = 0; $i -lt $headerCount; $i++) {
    $key = BE32 $d (24 + $i * 8)
    $value = [int64](BE32 $d (28 + $i * 8))   # some header values are addresses above 2^31
    if ($key -eq 0x3FF) { $formatInfo = [int]$value }
    if ($key -eq 0x2FF) { $resourceInfo = [int]$value }
}
if ($formatInfo -lt 0 -or $resourceInfo -lt 0) { throw "default.xex has no resource / format information" }
$encryption = BE16 $d ($formatInfo + 4)
$compression = BE16 $d ($formatInfo + 6)
if ($compression -ne 1) { throw "default.xex uses compression type $compression (only 'basic' is handled)" }

# ---- the program image ----
$length = ($d.Length - $peOffset) - (($d.Length - $peOffset) % 16)
$data = New-Object byte[] $length
[Array]::Copy($d, $peOffset, $data, 0, $length)
if ($encryption -eq 1) {
    $fileKey = New-Object byte[] 16
    [Array]::Copy($d, $security + 0x150, $fileKey, 0, 16)
    $plain = $null
    foreach ($k in "20B185A59D28FDC340583FBB0896BF91", "00000000000000000000000000000000") {   # retail, then devkit
        $kb = [byte[]]($k -split '(..)' -ne '' | ForEach-Object { [Convert]::ToByte($_, 16) })
        $session = Decrypt $kb ([System.Security.Cryptography.CipherMode]::ECB) $fileKey
        $try = Decrypt $session ([System.Security.Cryptography.CipherMode]::CBC) $data
        if ($try[0] -eq 0x4D -and $try[1] -eq 0x5A) { $plain = $try; break }   # "MZ"
    }
    if (-not $plain) { throw "could not decrypt default.xex" }
} else {
    $plain = $data
}
$image = New-Object IO.MemoryStream
$blocks = ((BE32 $d $formatInfo) - 8) / 8
$p = 0
for ($i = 0; $i -lt $blocks; $i++) {
    $size = [int](BE32 $d ($formatInfo + 8 + $i * 8))
    $zeros = [int](BE32 $d ($formatInfo + 12 + $i * 8))
    $image.Write($plain, $p, [Math]::Min($size, $plain.Length - $p)); $p += $size
    if ($zeros -gt 0) { $z = New-Object byte[] $zeros; $image.Write($z, 0, $zeros) }
}
$img = $image.ToArray()
$loadAddress = [int64]2181038080   # 0x82000000 (a PowerShell 0x8... literal would be a negative Int32)

# ---- the XDBF resource and its title icon ----
$png = $null
$resources = ((BE32 $d $resourceInfo) - 4) / 16
for ($r = 0; $r -lt $resources -and -not $png; $r++) {
    $e = $resourceInfo + 4 + $r * 16
    $at = [int64](BE32 $d ($e + 8)) - $loadAddress
    if ($at -lt 0 -or $at + 24 -gt $img.Length) { continue }
    if ([Text.Encoding]::ASCII.GetString($img, [int]$at, 4) -ne "XDBF") { continue }
    $x = [int]$at
    $entryTable = [int](BE32 $img ($x + 8))
    $entryCount = [int](BE32 $img ($x + 12))
    $freeTable = [int](BE32 $img ($x + 16))
    $dataStart = $x + 24 + $entryTable * 18 + $freeTable * 8
    for ($i = 0; $i -lt $entryCount; $i++) {
        $o = $x + 24 + $i * 18
        $ns = BE16 $img $o
        $idHigh = BE32 $img ($o + 2)
        $idLow = BE32 $img ($o + 6)
        if ($ns -eq 2 -and $idHigh -eq 0 -and $idLow -eq 0x8000) {
            $off = [int](BE32 $img ($o + 10)); $len = [int](BE32 $img ($o + 14))
            $png = New-Object byte[] $len
            [Array]::Copy($img, $dataStart + $off, $png, 0, $len)
            break
        }
    }
}
if (-not $png -or $png[1] -ne 0x50) { throw "no title icon found in default.xex" }

# ---- .ico (32-bit bitmap with alpha: every resource compiler takes this form) ----
Add-Type -AssemblyName System.Drawing
$bmp = New-Object System.Drawing.Bitmap (New-Object IO.MemoryStream (, $png))
$w = $bmp.Width; $h = $bmp.Height
$maskRow = [int]([Math]::Ceiling($w / 32.0) * 4)
$pixels = New-Object byte[] ($w * $h * 4)
for ($y = 0; $y -lt $h; $y++) {
    $row = ($h - 1 - $y) * $w * 4          # bottom-up
    for ($xx = 0; $xx -lt $w; $xx++) {
        $c = $bmp.GetPixel($xx, $y)
        $i = $row + $xx * 4
        $pixels[$i] = $c.B; $pixels[$i + 1] = $c.G; $pixels[$i + 2] = $c.R; $pixels[$i + 3] = $c.A
    }
}
$bmp.Dispose()
$mask = New-Object byte[] ($maskRow * $h)   # all 0: the alpha channel decides
$dibSize = 40 + $pixels.Length + $mask.Length
$ms = New-Object IO.MemoryStream
$bw = New-Object IO.BinaryWriter $ms
$bw.Write([uint16]0); $bw.Write([uint16]1); $bw.Write([uint16]1)                  # icon file, 1 picture
$bw.Write([byte]($(if ($w -ge 256) { 0 } else { $w }))); $bw.Write([byte]($(if ($h -ge 256) { 0 } else { $h })))
$bw.Write([byte]0); $bw.Write([byte]0); $bw.Write([uint16]1); $bw.Write([uint16]32)
$bw.Write([uint32]$dibSize); $bw.Write([uint32]22)
$bw.Write([uint32]40); $bw.Write([int32]$w); $bw.Write([int32]($h * 2)); $bw.Write([uint16]1); $bw.Write([uint16]32)
$bw.Write([uint32]0); $bw.Write([uint32]($pixels.Length + $mask.Length)); $bw.Write([int32]0); $bw.Write([int32]0)
$bw.Write([uint32]0); $bw.Write([uint32]0)
$bw.Write($pixels); $bw.Write($mask)
$bw.Flush()
New-Item -ItemType Directory -Force (Split-Path -Parent $Out) | Out-Null
[IO.File]::WriteAllBytes($Out, $ms.ToArray())
Write-Host "Game icon: $Out ($w x $h)"
