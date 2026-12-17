# play.ps1 - starts the Saints Row PC test build (Play.bat and the Desktop shortcut run this).
# First time only: checks the PC, asks for the game (a disc image .iso, or default.xex of an extracted game),
# copies the game files out of an .iso, makes the keyboard button pictures and offers a Desktop shortcut.
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
Add-Type -AssemblyName System.Windows.Forms
[System.Windows.Forms.Application]::EnableVisualStyles()
$title = "Saints Row PC"
function Say($text, $icon = "Information") { [System.Windows.Forms.MessageBox]::Show($text, $title, "OK", $icon) | Out-Null }
function Fail($text) { Say $text "Error"; exit 0 }   # exit 0: the message box already explained it (Play.bat pauses only on unexpected errors)
function Ask($text) { [System.Windows.Forms.MessageBox]::Show($text, $title, "YesNo", "Question") -eq "Yes" }

# ---- unzipped? (opening Play.bat straight from inside the zip only unpacks Play.bat) ----
if (-not (Test-Path (Join-Path $here "saintsrow.exe"))) {
    Fail "Please unzip the download first:`n`n1. Right-click the zip file and choose ""Extract All..."".`n2. Open the new folder and double-click Play.bat there."
}

# ---- first start: let Windows run our files without "downloaded from the internet" warnings ----
$marker = Join-Path $here "logs\.ready"
if (-not (Test-Path $marker)) {
    Get-ChildItem $here -Recurse -File -ErrorAction SilentlyContinue | Unblock-File -ErrorAction SilentlyContinue
}

# ---- this PC ----
Add-Type -Namespace SrPc -Name Cpu -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint feature);'
if (-not [SrPc.Cpu]::IsProcessorFeaturePresent(40)) {   # PF_AVX2_INSTRUCTIONS_AVAILABLE
    Fail "Sorry - this PC's processor is too old for this build (it needs AVX2: Intel 4th generation / AMD Ryzen or newer)."
}
if (-not (Test-Path (Join-Path $here "vcruntime140.dll"))) {   # the package normally brings these files
    $sys = [Environment]::GetFolderPath("System")
    if (-not (Test-Path (Join-Path $sys "vcruntime140_1.dll")) -or -not (Test-Path (Join-Path $sys "msvcp140.dll"))) {
        if (Ask "One Microsoft component (Visual C++ Redistributable) is missing.`n`nDownload it now? Run the downloaded file, click Install, then start Play.bat again.") {
            Start-Process "https://aka.ms/vs/17/release/vc_redist.x64.exe"
        }
        exit 0
    }
}

# ---- copying a disc image (.iso) out (Xbox DVD file system) ----
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
public static class SrIso {
    // Where the game's file system starts in the image: rebuilt images, then XGD2, XGD3 and XGD1 discs.
    static readonly long[] Starts = { 0, 0xFD90000, 0x2080000, 0x18300000 };
    const string Magic = "MICROSOFT*XBOX*MEDIA";
    public static long Total, Done;
    static long start;
    static FileStream iso;
    static readonly byte[] buffer = new byte[4 << 20];

    static byte[] Read(long at, int count) {
        byte[] b = new byte[count];
        iso.Seek(at, SeekOrigin.Begin);
        int got = 0;
        while (got < count) { int n = iso.Read(b, got, count - got); if (n <= 0) break; got += n; }
        return b;
    }
    public static bool Open(string path) {
        iso = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16);
        foreach (long s in Starts) {
            if (s + 0x10000 + 28 > iso.Length) continue;
            if (Encoding.ASCII.GetString(Read(s + 0x10000, 20)) == Magic) { start = s; return true; }
        }
        iso.Dispose(); iso = null;
        return false;
    }
    public static void Close() { if (iso != null) { iso.Dispose(); iso = null; } }
    static void Root(out uint sector, out uint size) {
        byte[] v = Read(start + 0x10000, 28);
        sector = BitConverter.ToUInt32(v, 20);
        size = BitConverter.ToUInt32(v, 24);
    }
    // Directory entries form a tree: left / right links (in 4-byte units), first sector, size, attributes, name.
    static void Walk(byte[] dir, int off, string outDir, bool write, HashSet<int> seen) {
        if (off < 0 || off + 14 > dir.Length || !seen.Add(off)) return;
        ushort left = BitConverter.ToUInt16(dir, off), right = BitConverter.ToUInt16(dir, off + 2);
        if (left == 0xFFFF) return;  // padding
        uint sector = BitConverter.ToUInt32(dir, off + 4), size = BitConverter.ToUInt32(dir, off + 8);
        byte attr = dir[off + 12], len = dir[off + 13];
        if (off + 14 + len > dir.Length) return;
        string name = Encoding.ASCII.GetString(dir, off + 14, len);
        if (left != 0) Walk(dir, left * 4, outDir, write, seen);
        if (name.Length > 0 && name.IndexOfAny(Path.GetInvalidFileNameChars()) < 0 && name != "." && name != "..") {
            string path = Path.Combine(outDir, name);
            if ((attr & 0x10) != 0) {
                if (write) Directory.CreateDirectory(path);
                if (size > 0) Walk(Read(start + (long)sector * 2048, (int)size), 0, path, write, new HashSet<int>());
            } else if (!write) {
                Total += size;
            } else {
                iso.Seek(start + (long)sector * 2048, SeekOrigin.Begin);
                using (FileStream o = new FileStream(path, FileMode.Create, FileAccess.Write)) {
                    long left_bytes = size;
                    while (left_bytes > 0) {
                        int n = iso.Read(buffer, 0, (int)Math.Min(buffer.Length, left_bytes));
                        if (n <= 0) throw new IOException("The disc image ends early - it may be damaged or incomplete.");
                        o.Write(buffer, 0, n);
                        left_bytes -= n;
                        Done += n;
                    }
                }
            }
        }
        if (right != 0) Walk(dir, right * 4, outDir, write, seen);
    }
    static void Run(string outDir, bool write) {
        uint sector, size;
        Root(out sector, out size);
        Walk(Read(start + (long)sector * 2048, (int)size), 0, outDir, write, new HashSet<int>());
    }
    public static long Measure() { Total = 0; Run("", false); return Total; }
    public static void Extract(string outDir) { Done = 0; Directory.CreateDirectory(outDir); Run(outDir, true); }
    // On its own thread, so the window can show progress; Error holds what went wrong, if anything.
    public static string Error;
    public static System.Threading.Thread ExtractInBackground(string outDir) {
        Error = null;
        var t = new System.Threading.Thread(() => { try { Extract(outDir); } catch (Exception e) { Error = e.Message; } });
        t.IsBackground = true;
        t.Start();
        return t;
    }
}
'@

function Test-GameFolder($p) { $p -and (Test-Path (Join-Path $p "default.xex")) -and (Test-Path (Join-Path $p "packfiles")) }

function Copy-FromIso($isoPath) {
    $dest = Join-Path $here "game"
    if (-not [SrIso]::Open($isoPath)) {
        Fail "That file isn't an Xbox 360 disc image that can be read.`n`n$isoPath`n`nUse a disc image (.iso) of Saints Row, or an extracted copy of the game."
    }
    try {
        $need = [SrIso]::Measure()
        $free = (New-Object System.IO.DriveInfo ([System.IO.Path]::GetPathRoot($here))).AvailableFreeSpace
        if ($free -lt $need + 500MB) {
            Fail ("Not enough free space to copy the game files: {0:N1} GB is needed on this drive, {1:N1} GB is free.`n`nFree up some space, or move this folder to a drive with more room, then try again." -f ($need / 1GB), ($free / 1GB))
        }
        Write-Host ""
        Write-Host ("  Copying the game files out of the disc image ({0:N1} GB). This takes a few minutes..." -f ($need / 1GB))
        $job = [SrIso]::ExtractInBackground($dest)
        while ($job.IsAlive) {
            $pct = if ($need -gt 0) { [int](100 * [SrIso]::Done / $need) } else { 0 }
            Write-Progress -Activity "Setting up Saints Row" -Status "Copying game files: $pct %" -PercentComplete ([Math]::Min($pct, 100))
            Start-Sleep -Milliseconds 300
        }
        Write-Progress -Activity "Setting up Saints Row" -Completed
        if ([SrIso]::Error) { throw [SrIso]::Error }
    } catch {
        Fail "Copying the game files failed:`n`n$($_.Exception.Message)`n`nPress ""Report a problem"" if this keeps happening."
    } finally {
        [SrIso]::Close()
    }
    if (-not (Test-GameFolder $dest)) {
        Fail "The disc image was copied, but it doesn't look like Saints Row (no default.xex and packfiles folder). Make sure it's the Xbox 360 Saints Row disc."
    }
    Write-Host "  Done - the game files are in the ""game"" folder here. You can delete the .iso if you like."
    return $dest
}

# ---- the game ----
$cfg = Join-Path $here "game_folder.txt"
$game = if (Test-Path $cfg) { (Get-Content $cfg -Raw).Trim() } else { "" }
if (-not (Test-GameFolder $game) -and (Test-GameFolder (Join-Path $here "game"))) { $game = Join-Path $here "game" }
if (-not (Test-GameFolder $game)) {
    Say "Welcome! First-time setup: show me where your Saints Row (Xbox 360) game is.`n`nIn the next window pick either:`n  - the game's disc image (a .iso file), or`n  - default.xex in a folder with the extracted game.`n`nYou only have to do this once."
    $d = New-Object System.Windows.Forms.OpenFileDialog
    $d.Title = "Find your Saints Row game: the .iso file or default.xex"
    $d.Filter = "Saints Row game (disc image or default.xex)|*.iso;default.xex|All files|*.*"
    if ($d.ShowDialog() -ne "OK") { exit 0 }
    $pick = $d.FileName
    if ($pick -like "*.xex") {
        $game = Split-Path -Parent $pick
        if (-not (Test-GameFolder $game)) { Fail "There's no packfiles folder next to that default.xex.`n`n$game`n`nPick default.xex in the folder of the full extracted game, or the game's .iso file." }
    } else {
        $game = Copy-FromIso $pick
    }
}
Set-Content -Path $cfg -Value $game

# ---- the right version of the game? ----
# This build was made from one particular default.xex. Another version (a different disc or region) runs code that
# doesn't match it, so it would crash or misbehave. Ask once per different file.
$expectedFile = Join-Path $here "game_version.txt"
if (Test-Path $expectedFile) {
    $expected = (Get-Content $expectedFile -Raw).Trim()
    $actual = (Get-FileHash -Algorithm SHA1 -LiteralPath (Join-Path $game "default.xex")).Hash
    $okFile = Join-Path $here "logs\game_version_ok.txt"
    $acceptedBefore = (Test-Path $okFile) -and ((Get-Content $okFile -Raw).Trim() -eq $actual)
    if ($expected -and $actual -ne $expected -and -not $acceptedBefore) {
        $start = Ask ("Your copy of Saints Row is a different version from the one this build was made for " +
            "(its default.xex doesn't match).`n`nThe game will probably crash or behave strangely. Start it anyway?")
        if (-not $start) { exit 0 }
        New-Item -ItemType Directory -Force (Split-Path -Parent $okFile) | Out-Null
        Set-Content -Path $okFile -Value $actual
    }
}

# ---- keyboard button pictures (made once from the game files) ----
$logs = Join-Path $here "logs"
New-Item -ItemType Directory -Force $logs | Out-Null
$bin = Join-Path $here "kbm_glyphs.bin"
$tool = Join-Path $here "tools\kbm_glyphs.exe"
if (-not (Test-Path $bin) -and (Test-Path $tool)) {
    Write-Host "  Making the keyboard button pictures..."
    & $tool (Join-Path $game "packfiles") $bin *> (Join-Path $logs "kbm_glyphs_log.txt")
}

# ---- first start: Desktop shortcut ----
if (-not (Test-Path $marker)) {
    if (Ask "Put a ""Saints Row"" shortcut on your Desktop, so you can start the game from there next time?") {
        $lnk = Join-Path ([Environment]::GetFolderPath("Desktop")) "Saints Row.lnk"
        $s = (New-Object -ComObject WScript.Shell).CreateShortcut($lnk)
        $s.TargetPath = Join-Path $here "Play.bat"
        $s.WorkingDirectory = $here
        $s.IconLocation = (Join-Path $here "saintsrow.exe") + ",0"
        $s.WindowStyle = 7   # the small setup window starts minimised
        $s.Description = "Saints Row PC"
        $s.Save()
    }
    New-Item -ItemType File -Force $marker | Out-Null
}

# ---- start ----
Start-Process -FilePath (Join-Path $here "saintsrow.exe") -ArgumentList "--game_data_root=`"$game`"" -WorkingDirectory $here
