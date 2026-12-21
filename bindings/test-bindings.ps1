<#
Smoke-tests the Python, C# and Rust bindings against a freshly built shared DLL.

Only these functions are called: dl_version, dl_config_init, dl_create,
dl_get_stats, dl_current_zoom, dl_is_active, dl_destroy. Nothing zooms, toggles,
resets, sets focus or runs the self-test, so nothing is drawn on screen.
dl_get_stats checks are skipped (reported as SKIP) if the DLL does not export it.

Usage: pwsh bindings/test-bindings.ps1 [-Work <scratch dir>]
#>
param(
  [string]$Work = (Join-Path ([IO.Path]::GetTempPath()) 'deskloupe-bindings-work')
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$results = [ordered]@{}
New-Item -ItemType Directory -Force $Work | Out-Null

# --- build the shared DLL ----------------------------------------------------
$vcvars = Join-Path ${env:ProgramFiles} 'Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
  if (Test-Path $vswhere) {
    $inst = & $vswhere -latest -products * -property installationPath
    $vcvars = Join-Path $inst 'VC\Auxiliary\Build\vcvars64.bat'
  }
}
$build = Join-Path $Work 'dlshared'
$cmd = "call `"$vcvars`" >nul 2>&1 && cmake -S `"$repo`" -B `"$build`" -G Ninja -DCMAKE_BUILD_TYPE=Release -DDESKLOUPE_SHARED=ON -DDESKLOUPE_BUILD_APP=OFF -DDESKLOUPE_BUILD_TESTS=OFF && cmake --build `"$build`""
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { Write-Host 'FAIL  build of deskloupe.dll'; exit 1 }
$dll = Join-Path $build 'deskloupe.dll'
if (-not (Test-Path $dll)) { Write-Host "FAIL  $dll missing"; exit 1 }

# Does this DLL export dl_get_stats? (read the export table with dumpbin)
$hasStats = $false
$dumpCmd = "call `"$vcvars`" >nul 2>&1 && dumpbin /exports `"$dll`""
if ((cmd /c $dumpCmd) -match 'dl_get_stats') { $hasStats = $true }
Write-Host ("dl_get_stats exported: {0}" -f $hasStats)
$statsArg = [int]$hasStats

# --- Python ------------------------------------------------------------------
$py = @'
import os, sys
sys.path.insert(0, os.path.join(sys.argv[1], "bindings", "python"))
os.environ["DESKLOUPE_DLL"] = sys.argv[2]
import deskloupe
v = deskloupe.version()
assert v, "empty version"
with deskloupe.Engine(dll=sys.argv[2]) as e:
    assert abs(e.zoom - 1.0) < 1e-6, e.zoom
    assert e.active is False
    if sys.argv[3] == "1":
        assert e.stats().active is False
print("python ok", v)
'@
$pyFile = Join-Path $Work 'smoke.py'
Set-Content $pyFile $py
$out = & python $pyFile $repo $dll $statsArg 2>&1
if ($LASTEXITCODE -eq 0) { $results['python'] = 'PASS' } else { $results['python'] = 'FAIL'; Write-Host $out }

# --- C# ----------------------------------------------------------------------
$cs = @'
using System;
using DeskLoupe;
static class Smoke {
  static int Main(string[] a) {
    string v = Engine.Version;
    if (string.IsNullOrEmpty(v)) return 1;
    DlConfig c = Engine.DefaultConfig();
    using (Engine e = new Engine(c, null)) {
      if (Math.Abs(e.Zoom - 1.0) > 1e-6) return 2;
      if (e.Active) return 3;
      if (a.Length > 0 && a[0] == "1" && e.GetStats().Active) return 4;
    }
    Console.WriteLine("csharp ok " + v);
    return 0;
  }
}
'@
$csDir = Join-Path $Work 'cs'
New-Item -ItemType Directory -Force $csDir | Out-Null
Set-Content (Join-Path $csDir 'Smoke.cs') $cs
Copy-Item (Join-Path $repo 'bindings\csharp\DeskLoupe.cs') $csDir -Force
Copy-Item $dll $csDir -Force
$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
& $csc /nologo /platform:x64 /out:"$csDir\smoke.exe" "$csDir\Smoke.cs" "$csDir\DeskLoupe.cs"
if ($LASTEXITCODE -ne 0) { $results['csharp'] = 'FAIL' } else {
  $out = & "$csDir\smoke.exe" $statsArg 2>&1
  if ($LASTEXITCODE -eq 0) { $results['csharp'] = 'PASS' } else { $results['csharp'] = 'FAIL'; Write-Host $out }
}

# --- Rust --------------------------------------------------------------------
if (-not (Get-Command cargo -ErrorAction SilentlyContinue) -and (Test-Path "$env:USERPROFILE\.cargo\bin\cargo.exe")) { $env:Path += ";$env:USERPROFILE\.cargo\bin" }
if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
  $results['rust'] = 'SKIP (cargo not found)'
} elseif (-not $hasStats) {
  # The crate declares dl_get_stats, so linking needs a DLL that exports it.
  $results['rust'] = 'SKIP (DLL lacks dl_get_stats; needs the new engine)'
} else {
  $env:DESKLOUPE_LIB_DIR = $build
  $env:CARGO_TARGET_DIR = Join-Path $Work 'rust-target'
  Push-Location (Join-Path $repo 'bindings\rust')
  try {
    # linking the import lib needs the MSVC linker environment
    $rc = "call `"$vcvars`" >nul 2>&1 && cargo build --example smoke --features stats 2>&1"
    cmd /c $rc
    if ($LASTEXITCODE -ne 0) { $results['rust'] = 'FAIL' } else {
      Copy-Item $dll (Join-Path $env:CARGO_TARGET_DIR 'debug\examples') -Force
      $out = & (Join-Path $env:CARGO_TARGET_DIR 'debug\examples\smoke.exe') 2>&1
      if ($LASTEXITCODE -eq 0) { $results['rust'] = 'PASS' } else { $results['rust'] = 'FAIL'; Write-Host $out }
    }
  } finally { Pop-Location }
}

Write-Host ''
$bad = 0
foreach ($k in $results.Keys) {
  Write-Host ("{0,-7} {1}" -f $results[$k], $k)
  if ($results[$k] -eq 'FAIL') { $bad++ }
}
if (-not $hasStats) { Write-Host 'SKIP    dl_get_stats checks (DLL does not export it)' }
exit ([int]($bad -gt 0))
