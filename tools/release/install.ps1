# Installs Tern on Windows (x86-64): the archive made by tools/release/package.sh, checked against
# SHA256SUMS, and the C compiler Tern needs (a pinned llvm-mingw), both under
# %LOCALAPPDATA%\tern, with `tern` on your PATH. The site serves this file as
# https://ternlang.dev/install.ps1.
#
#     irm https://ternlang.dev/install.ps1 | iex
#
# Running it again updates in place. No administrator rights needed.
param(
    [string]$Base = "https://dxip8h5rbohq9.cloudfront.net/releases/latest",   # a URL or a directory
    [string]$To = "$env:LOCALAPPDATA\tern"
)
& {
    $ErrorActionPreference = "Stop"
    $ProgressPreference = "SilentlyContinue"         # (Windows PowerShell's progress bar makes downloads crawl)
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor 3072    # TLS 1.2
    $tar = "$env:SystemRoot\System32\tar.exe"        # (not Git's, which can't read zip files or C:\ names)
    $mingw = "llvm-mingw-20261215-ucrt-x86_64"
    $mingwSum = "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797"

    function Say($text) { Write-Host "tern-install: $text" }
    function Fetch($from, $file) {
        if ($from -notmatch '^https?://') { Copy-Item -LiteralPath $from $file; return }
        for ($try = 1; ; $try++) {
            try { Invoke-WebRequest -UseBasicParsing $from -OutFile $file; return }
            catch { if ($try -ge 3) { throw "download failed: $from ($_)" }; Start-Sleep 2 }
        }
    }
    function Check($file, $want, $what) {
        if ((Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash -ne $want) { throw "checksum mismatch for $what (try again)" }
    }
    function Unpack($file, $dir) {
        New-Item -ItemType Directory -Force $dir | Out-Null
        & $tar -xf $file -C $dir
        if ($LASTEXITCODE -ne 0) { throw "couldn't unpack $file" }
    }
    # puts a directory in place whole: an update never mixes old and new files
    function Swap($new, $dir) {
        if (Test-Path -LiteralPath "$dir.old") { Remove-Item -Recurse -Force -LiteralPath "$dir.old" }
        if (Test-Path -LiteralPath $dir) {
            try { Move-Item -LiteralPath $dir "$dir.old" }
            catch { throw "can't replace $dir (close programs and terminals using it): $_" }
        }
        Move-Item -LiteralPath $new $dir
        Remove-Item -Recurse -Force -LiteralPath "$dir.old" -ErrorAction SilentlyContinue
    }

    if (-not [Environment]::Is64BitOperatingSystem) { throw "Tern needs 64-bit Windows" }
    if (-not (Test-Path $tar)) { throw "Tern needs Windows 10 (1803) or later" }
    New-Item -ItemType Directory -Force $To | Out-Null
    $tmp = Join-Path $To ("install-" + [Guid]::NewGuid().ToString("N").Substring(0, 8))    # (the same disk: moves, not copies)
    New-Item -ItemType Directory $tmp | Out-Null
    try {
        Say "downloading Tern"
        $name = "tern-windows-x86_64.tar.gz"
        Fetch "$Base/$name" "$tmp\$name"
        Fetch "$Base/SHA256SUMS" "$tmp\SHA256SUMS"
        $line = Get-Content "$tmp\SHA256SUMS" | Where-Object { $_ -like "* $name" } | Select-Object -First 1
        if (-not $line) { throw "SHA256SUMS has no entry for $name" }
        Check "$tmp\$name" ($line -split " ")[0] $name
        Unpack "$tmp\$name" "$tmp\t"
        & "$tmp\t\tern\bin\tern.exe" version | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "the downloaded tern doesn't run on this machine" }

        $cc = "$To\llvm-mingw"
        if (-not (Test-Path "$cc\$mingw.txt")) {     # (names the version that's there)
            Say "downloading the C compiler Tern uses ($mingw, 190 MB; once)"
            Fetch "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$mingw.zip" "$tmp\m.zip"
            Check "$tmp\m.zip" $mingwSum $mingw
            Unpack "$tmp\m.zip" "$tmp\m"
            Set-Content "$tmp\m\$mingw\$mingw.txt" "installed by Tern's install.ps1"
            Swap "$tmp\m\$mingw" $cc
        }
        Swap "$tmp\t\tern" "$To\root"
    } finally { Remove-Item -Recurse -Force -LiteralPath $tmp -ErrorAction SilentlyContinue }

    # the user's PATH, keeping entries like %USERPROFILE%\bin as they are written
    $bin = "$To\root\bin"
    $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey("Environment", $true)
    $path = [string]$key.GetValue("Path", "", "DoNotExpandEnvironmentNames")
    if (($path -split ";") -notcontains $bin) {
        $key.SetValue("Path", (@($path.TrimEnd(";"), $bin) | Where-Object { $_ }) -join ";", "ExpandString")
        [Environment]::SetEnvironmentVariable("TERN_INSTALL_TMP", $null, "User")     # (tells running programs that it changed)
        Say "added $bin to your PATH: new terminals have it"
    }
    $key.Close()
    if (($env:Path -split ";") -notcontains $bin) { $env:Path += ";$bin" }
    Say "installed Tern $((Get-Content "$To\root\VERSION" -TotalCount 1)) in $To"
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) {
        Say 'packages (tern get) and "import tls" need Git: https://git-scm.com/downloads/win'
    }
    Say "try: tern new hello; cd hello; tern run main.tn -- --help"
}
