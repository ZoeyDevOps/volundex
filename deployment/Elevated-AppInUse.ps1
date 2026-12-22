#Requires -Version 5.1
# Volundex has no console window, so it is often still open when an update or an
# uninstall arrives. This proves, on a real install, that neither is blocked by
# it and that the open window keeps working. Run elevated, after
# Elevated-Checks.ps1; it ends like that script: the MSI installed, nothing running.
# Log: %TEMP%\volundex-elevated-appinuse.log, with PACKAGE-HEADER hashes and a RESULT line.
$ErrorActionPreference = 'Continue'
$root  = Split-Path -Parent $PSScriptRoot
$msi   = Join-Path $root 'dist\volundex-1.0.0.msi'
$setup = Join-Path $root 'dist\volundex-setup-1.0.0.exe'
$want  = @{ 'volundex.exe' = (Join-Path $root 'build2\volundex.exe'); 'VolundexApp.exe' = (Join-Path $root 'build2\VolundexApp.exe') }
$pf    = Join-Path $env:ProgramFiles 'Volundex'
$exe   = Join-Path $pf 'volundex.exe'
$code  = '{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}'
$arp   = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\$code"
$menu  = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\Volundex\Volundex.lnk'
$log   = Join-Path $env:TEMP 'volundex-elevated-appinuse.log'
$port  = 8798
$pass = 0; $fail = 0
function Say($s) { Add-Content -Path $log -Value $s -Encoding UTF8; Write-Host $s }
function Check($n, $ok, $d) { if ($ok) { $script:pass++; Say "PASS  $n  $d" } else { $script:fail++; Say "FAIL  $n  $d" } }
function Sha($p) { if (Test-Path -LiteralPath $p) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash.ToLower() } else { 'MISSING' } }
function Msi($a) { (Start-Process msiexec -ArgumentList $a -Wait -PassThru).ExitCode }
function Until([scriptblock]$ok, [int]$sec) { $t = [DateTime]::UtcNow.AddSeconds($sec); while ([DateTime]::UtcNow -lt $t) { if (& $ok) { return $true }; Start-Sleep -Milliseconds 200 }; return [bool](& $ok) }
function Answers { try { (Invoke-WebRequest "http://127.0.0.1:$port/healthz" -UseBasicParsing -TimeoutSec 3).StatusCode -eq 200 } catch { $false } }
function Installed { @($want.Keys | Where-Object { (Sha (Join-Path $pf $_)) -ne (Sha $want[$_]) }).Count -eq 0 }
function Target { if (Test-Path -LiteralPath $menu) { $l = (New-Object -ComObject WScript.Shell).CreateShortcut($menu); ("{0} {1}" -f $l.TargetPath, $l.Arguments).Trim() } else { 'MISSING' } }
function Open-Volundex { $p = Start-Process $exe -ArgumentList @('serve', '--port', "$port", '--no-token') -WindowStyle Hidden -PassThru; [void](Until { Answers } 15); return $p }
function Close-Volundex($p) { if ($p -and -not $p.HasExited) { Stop-Process -Id $p.Id -Force; [void]$p.WaitForExit(10000) } }   # only the one started here

Add-Type -TypeDefinition @'
using System; using System.Text; using System.Runtime.InteropServices;
public static class AppWindow {
  delegate bool Each(IntPtr w, IntPtr p);
  [DllImport("user32")] static extern bool EnumWindows(Each f, IntPtr p);
  [DllImport("user32")] static extern bool IsWindowVisible(IntPtr w);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr w, StringBuilder s, int n);
  [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr w, StringBuilder s, int n);
  [DllImport("user32")] public static extern uint GetWindowThreadProcessId(IntPtr w, out uint pid);
  [DllImport("user32")] public static extern bool PostMessage(IntPtr w, uint m, IntPtr a, IntPtr b);
  [DllImport("kernel32")] static extern IntPtr OpenProcess(uint access, bool inherit, uint pid);
  [DllImport("kernel32")] static extern bool CloseHandle(IntPtr h);
  [DllImport("advapi32")] static extern bool OpenProcessToken(IntPtr p, uint access, out IntPtr t);
  [DllImport("advapi32")] static extern bool GetTokenInformation(IntPtr t, int what, out int value, int size, out int need);
  // The browser window that shows Volundex, or zero.
  public static IntPtr Find() {
    IntPtr found = IntPtr.Zero;
    EnumWindows((w, p) => { var t = new StringBuilder(300); var c = new StringBuilder(100); GetWindowText(w, t, 300); GetClassName(w, c, 100);
      if (IsWindowVisible(w) && t.ToString().StartsWith("Volundex") && c.ToString().StartsWith("Chrome_WidgetWin")) { found = w; return false; } return true; }, IntPtr.Zero);
    return found;
  }
  // 1 = administrator rights, 0 = ordinary rights, -1 = cannot tell.
  public static int Elevated(uint pid) {
    IntPtr p = OpenProcess(0x1000, false, pid), t; int v = -1, n; if (p == IntPtr.Zero) return -1;
    if (OpenProcessToken(p, 8, out t)) { if (!GetTokenInformation(t, 20, out v, 4, out n)) v = -1; CloseHandle(t); }
    CloseHandle(p); return v;
  }
}
'@

Set-Content -Path $log -Value ("elevated-appinuse " + (Get-Date -Format o)) -Encoding UTF8
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'FAIL  not elevated'; Say 'RESULT 0 passed, 1 failed'; exit 1 }
Say ("PACKAGE-HEADER utc=" + (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'))
foreach ($p in @($want['volundex.exe'], $want['VolundexApp.exe'], $msi, $setup)) { Say ("PACKAGE-HEADER {0} sha256={1} bytes={2}" -f (Split-Path $p -Leaf), (Sha $p), (Get-Item -LiteralPath $p).Length) }

# ---- MSI
if (-not (Installed)) { $rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart'); Say "precondition MSI install rc=$rc" }
Check 'MSI installs both programs' (Installed) ''
Check 'MSI Start menu opens the app' ((Target) -eq (Join-Path $pf 'VolundexApp.exe')) (Target)
$menuCmd = (& $exe --register-context-menu --print-only 2>&1 | ForEach-Object { "$_" }) -join "`n"
Check 'Explorer entry would open the app' ($menuCmd.Contains('"' + (Join-Path $pf 'VolundexApp.exe') + '" "%1"')) ''
$p = Open-Volundex
Check 'Volundex is open (MSI)' ((Answers) -and -not $p.HasExited) "pid $($p.Id)"
# Started as administrator, the app must not give the browser those rights.
if ([AppWindow]::Find() -ne [IntPtr]::Zero) { Check 'browser rights: no Volundex window open before the test' $false '' } else {
  $a = Start-Process $exe -ArgumentList @('serve', '--app', '--no-history') -WindowStyle Hidden -PassThru
  [void](Until { [AppWindow]::Find() -ne [IntPtr]::Zero } 20)
  $w = [AppWindow]::Find(); $bp = [uint32]0; [void][AppWindow]::GetWindowThreadProcessId($w, [ref]$bp)
  Check 'the app window opens from an administrator process' ($w -ne [IntPtr]::Zero) "browser pid $bp"
  Check 'its browser has ordinary rights, Volundex has administrator rights' ([AppWindow]::Elevated($bp) -eq 0 -and [AppWindow]::Elevated([uint32]$a.Id) -eq 1) ("browser {0}, Volundex {1}" -f [AppWindow]::Elevated($bp), [AppWindow]::Elevated([uint32]$a.Id))
  $line = "$((Get-CimInstance Win32_Process -Filter "ProcessId=$bp").CommandLine)"
  Check 'no access token on the command line of the browser' ($line -notmatch '[?&]token=') ''
  if ($w -ne [IntPtr]::Zero) { [void][AppWindow]::PostMessage($w, 0x10, [IntPtr]::Zero, [IntPtr]::Zero) }
  Check 'closing the window ends Volundex' ($a.WaitForExit(20000)) "pid $($a.Id)"
  Close-Volundex $a
}
$rc = Msi @('/i', "`"$msi`"", 'REINSTALL=ALL', 'REINSTALLMODE=amus', '/qn', '/norestart')
Check 'MSI repair while open succeeds' ($rc -in 0, 3010) "rc=$rc"
Say ("      Volundex still open after the MSI repair: " + (-not $p.HasExited))
Close-Volundex $p
Check 'MSI repair leaves both programs intact' (Installed) ''
$rc = Msi @('/x', $code, '/qn', '/norestart')
Check 'MSI uninstalls' ($rc -in 0, 3010 -and (Until { -not (Test-Path -LiteralPath $exe) } 20)) "rc=$rc"

# ---- setup
$q = Start-Process $setup -ArgumentList '/S' -Wait -PassThru
Check 'setup installs both programs' ($q.ExitCode -eq 0 -and (Until { Installed } 30)) "rc=$($q.ExitCode)"
Check 'setup Start menu opens the app' ((Target) -eq (Join-Path $pf 'VolundexApp.exe')) (Target)
$p = Open-Volundex
Check 'Volundex is open (setup)' ((Answers) -and -not $p.HasExited) "pid $($p.Id)"
$q = Start-Process $setup -ArgumentList '/S' -Wait -PassThru
$aside = @(Get-ChildItem -LiteralPath $pf -Filter '*.tmp' -File -ErrorAction SilentlyContinue)
Check 'setup over an open Volundex succeeds' ($q.ExitCode -eq 0 -and (Installed)) "rc=$($q.ExitCode)"
Check 'the open Volundex was moved aside and still answers' ($aside.Count -eq 1 -and (Answers) -and -not $p.HasExited) (($aside | ForEach-Object Name) -join ',')
$u = Start-Process (Join-Path $pf 'uninstall.exe') -ArgumentList '/S' -Wait -PassThru
# The uninstaller continues from a copy in %TEMP%, so its exit code comes early.
$gone = Until { -not (Test-Path -LiteralPath $exe) -and -not (Test-Path -LiteralPath (Join-Path $pf 'VolundexApp.exe')) -and -not (Test-Path $arp) -and -not (Test-Path -LiteralPath $menu) } 40
Check 'uninstall with Volundex open removes everything but the running copy' $gone "rc=$($u.ExitCode)"
Check 'the open Volundex still answers after the uninstall' ((Answers) -and -not $p.HasExited) ''
Close-Volundex $p
foreach ($f in @(Get-ChildItem -LiteralPath $pf -Filter '*.tmp' -File -ErrorAction SilentlyContinue)) { Remove-Item -LiteralPath $f.FullName -Force -ErrorAction SilentlyContinue }
if ((Test-Path -LiteralPath $pf) -and -not (Get-ChildItem -LiteralPath $pf -Force)) { Remove-Item -LiteralPath $pf -Force }
Check 'nothing is left in Program Files once it is closed' (-not (Test-Path -LiteralPath $pf)) $pf

$rc = Msi @('/i', "`"$msi`"", '/qn', '/norestart')
Check 'MSI installs again (handover)' ($rc -eq 0 -and (Installed)) "rc=$rc"
Say "RESULT $pass passed, $fail failed"
exit ([int]($fail -gt 0))
