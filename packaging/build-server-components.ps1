<#
.SYNOPSIS
Builds the server components that the Windows release archive links statically: OpenSSL (TLS) and nghttp2
(HTTP/2), from the sources that packaging/server-components.lock.toml pins. The Windows twin of
build-server-components.sh. PostgreSQL's libpq is not built: PostgreSQL on Windows is a limit of Neura 0.3.1.

.DESCRIPTION
Two steps, as CI runs them:

  build-server-components.ps1 -Fetch -Downloads DIR
      Downloads each pinned archive (and, where the lock names one, its detached signature) into DIR when it is
      missing or its SHA-256 differs, and verifies them. This is the only step that downloads.

  build-server-components.ps1 -Downloads DIR [-Jobs N] PREFIX
      Builds from the archives in DIR. It never downloads: an archive or signature that is missing, or that does
      not match the lock, stops the build. Every archive is checked against the lock's SHA-256 before it is
      unpacked, every signature against the pinned release key and signing subkey, and every licence text against
      the lock's license_sha256.

It writes:

  PREFIX\openssl     include\, lib\libssl.lib, lib\libcrypto.lib, bin\openssl.exe
  PREFIX\nghttp2     include\, lib\nghttp2.lib
  PREFIX\licenses    the two licence texts, for the archive's notices
  PREFIX\components.txt  the versions, source digests, the OpenSSL assembler (nasm and its version) and the
                     compiler

Configure Neura with:
  -DNEURA_ENABLE_SERVER_TLS=ON -DOPENSSL_ROOT_DIR=PREFIX\openssl -DOPENSSL_USE_STATIC_LIBS=ON
  -DNEURA_ENABLE_SERVER_HTTP2=ON -DNEURA_NGHTTP2_ROOT=PREFIX\nghttp2
  -DNEURA_SERVER_TEST_OPENSSL=PREFIX\openssl\bin\openssl.exe -DNEURA_COMPONENT_LICENSES=PREFIX\licenses

It runs in a Visual Studio x64 developer environment (cl, link, nmake on the path, as .github/actions/windows
sets up), and needs Perl (Strawberry Perl on the windows-2022 image), GnuPG (Git for Windows ships it), tar and
CMake. OpenSSL's assembler code (AES-NI, CLMUL and the other x86_64 routines) needs NASM, which is one more pinned
input of the lock: the official win64 archive, checked against the lock's SHA-256 and unpacked into the work
directory. Only that nasm.exe is used: it is put first on PATH for OpenSSL's configure and build, and the build stops
when another NASM would be found first, when its version is not the locked one, or when the built libcrypto lacks
the AES-NI and CLMUL routines. There is no no-asm fallback.

Every external program runs through Invoke-Step, which gives it a closed standard input, a time limit and a progress
line each minute. The script waits for the process, not for its output pipes to close, so a child that inherits them
and outlives its parent cannot hold the script. A step that exceeds its limit is killed with its children, and the
script stops naming the step and printing the end of its output: a tool that waits for input or never exits fails in
minutes, not at the job's own limit.

The libraries are static and use the static MSVC runtime (/MT), as Neura's Windows build does
(CMAKE_MSVC_RUNTIME_LIBRARY in cmake/NeuraWindows.cmake). No build machine path is compiled in: OpenSSL is
configured with a fixed prefix and installed under PREFIX through DESTDIR. Its OPENSSLDIR is the OpenSSL default on
Windows; Neura's TLS takes trust from the Windows ROOT store (src/nvm/tls_material.hpp), never from that directory.
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)] [string] $Prefix,
    [string] $Downloads,
    [ValidateRange(1, 64)] [int] $Jobs = 2,
    [switch] $Fetch
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

function Fail([string] $message) {
    Write-Error "build-server-components.ps1: $message" -ErrorAction Continue
    exit 1
}

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$lock = Join-Path $here 'server-components.lock.toml'
if (-not (Test-Path $lock -PathType Leaf)) { Fail "$lock is missing" }
$lockText = Get-Content -Raw -LiteralPath $lock

# The string value of KEY in [providers.SECTION].
function Lock-Value([string] $section, [string] $key) {
    $inside = $false
    foreach ($line in $lockText -split "`r?`n") {
        if ($line -eq "[providers.$section]") { $inside = $true; continue }
        if ($line -match '^\[') { $inside = $false }
        if ($inside -and $line -match "^\s*$([regex]::Escape($key))\s*=\s*`"([^`"]*)`"") { return $Matches[1] }
    }
    Fail "the lock has no $key for $section"
}

function Sha256([string] $path) { (Get-FileHash -Algorithm SHA256 -LiteralPath $path).Hash.ToLowerInvariant() }

function Find-Tool([string] $name, [string[]] $fallbacks) {
    $found = Get-Command $name -ErrorAction SilentlyContinue
    if ($found) { return $found.Source }
    foreach ($candidate in $fallbacks) { if (Test-Path $candidate -PathType Leaf) { return $candidate } }
    return $null
}

function Show-Tail([string] $path, [string] $label) {
    if ((Test-Path -LiteralPath $path -PathType Leaf) -and (Get-Item -LiteralPath $path).Length -gt 0) {
        Write-Host "---- end of $label ($path)"
        Get-Content -LiteralPath $path -Tail 60 | Write-Host
    }
}

function Last-Line([string] $path) {
    try {
        foreach ($candidate in $path, "$path.err") {
            if (Test-Path -LiteralPath $candidate -PathType Leaf) {
                $line = Get-Content -LiteralPath $candidate -Tail 1 -ErrorAction Stop
                if ($line) { return "$line" }
            }
        }
    } catch { }
    return '(no output yet)'
}

# Runs one external program and returns when it exits with status 0. Any other exit, or running past MINUTES, stops the
# script naming NAME and printing the end of the program's output. The program's standard input is closed at once, so
# a tool that reads input gets end-of-file instead of waiting for the runner. Its output goes to LOG (standard error
# to LOG.err), unbuffered so that the progress line shows the last line. The script waits for the process itself,
# never for its pipes to close, so a descendant that inherits the pipes and outlives the program cannot hold the
# script; a timed-out step is killed with its children.
function Invoke-Step([string] $name, [string] $program, [string[]] $arguments, [string] $log, [int] $minutes,
                     [string] $workingDirectory = (Get-Location).Path) {
    Write-Host "${name}: starting (limit $minutes min; output $log)"
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = $program
    foreach ($argument in $arguments) { $start.ArgumentList.Add($argument) }
    $start.WorkingDirectory = $workingDirectory
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardInput = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $outputFile = New-Object IO.FileStream($log, 'Create', 'Write', 'ReadWrite', 1)
    $errorFile = New-Object IO.FileStream("$log.err", 'Create', 'Write', 'ReadWrite', 1)
    try {
        $process = [Diagnostics.Process]::Start($start)
        try { $process.StandardInput.Close() } catch { }
        $copies = @($process.StandardOutput.BaseStream.CopyToAsync($outputFile),
                    $process.StandardError.BaseStream.CopyToAsync($errorFile))
        $clock = [Diagnostics.Stopwatch]::StartNew()
        $timedOut = $false
        while (-not $process.WaitForExit(60000)) {
            if ($clock.Elapsed.TotalMinutes -ge $minutes) {
                $timedOut = $true
                try { $process.Kill($true) } catch { }
                [void] $process.WaitForExit(30000)
                break
            }
            Write-Host "${name}: running for $([int] $clock.Elapsed.TotalMinutes) of $minutes min; last output: $(Last-Line $log)"
        }
        # The pipes close when the program and its descendants have exited; wait for the rest of the output briefly.
        try { [void] [Threading.Tasks.Task]::WaitAll($copies, 5000) } catch { }
        $status = if ($timedOut) { $null } else { $process.ExitCode }
    } finally {
        $outputFile.Dispose()
        $errorFile.Dispose()
    }
    if ($timedOut) {
        Show-Tail $log "$name output"
        Show-Tail "$log.err" "$name error output"
        Fail "$name ($(Split-Path -Leaf $program)) did not finish within $minutes minutes and was killed"
    }
    if ($status -ne 0) {
        Show-Tail $log "$name output"
        Show-Tail "$log.err" "$name error output"
        Fail "$name ($(Split-Path -Leaf $program)) exited with status $status"
    }
    Write-Host "${name}: done in $([int] $clock.Elapsed.TotalSeconds) s"
}

$gitUsr = 'C:\Program Files\Git\usr\bin'
$gpg = Find-Tool 'gpg' @("$gitUsr\gpg.exe")
if (-not $gpg) { Fail 'GnuPG (gpg) is required to verify release signatures' }
# Git for Windows' gpg is an MSYS program: it treats a path that does not start
# with '/' as relative, so C:\... becomes <cwd>/C:\... . Hand it MSYS paths
# (/c/...) through the cygpath beside it; a native gpg takes Windows paths as they are.
$cygpath = Join-Path (Split-Path -Parent $gpg) 'cygpath.exe'
function Gpg-Path([string] $path) {
    if (Test-Path $cygpath -PathType Leaf) {
        $log = Join-Path ([IO.Path]::GetTempPath()) ("neura-cygpath-" + [guid]::NewGuid().ToString('N') + '.log')
        Invoke-Step 'cygpath' $cygpath @('-u', $path) $log 1
        $converted = (Get-Content -LiteralPath $log -TotalCount 1)
        Remove-Item -Force -LiteralPath $log, "$log.err" -ErrorAction SilentlyContinue
        if (-not $converted) { Fail "cannot convert $path for gpg" }
        return $converted
    }
    return $path
}

if (-not $Downloads) {
    if (-not $Prefix) { Fail 'usage: build-server-components.ps1 [-Fetch] -Downloads DIR [-Jobs N] PREFIX' }
    $Downloads = Join-Path $Prefix 'downloads'
}
New-Item -ItemType Directory -Force -Path $Downloads | Out-Null
$Downloads = (Resolve-Path -LiteralPath $Downloads).Path

# Trusts only the pinned vendor key and signing subkey, in a keyring of its own for each verification.
function Verify-Signature([string] $section, [string] $signature, [string] $archive) {
    $primary = Lock-Value $section 'release_key'
    $signer = Lock-Value $section 'signing_subkey'
    $key = Join-Path $here "server-component-keys\$section.asc"
    if (-not (Test-Path $key -PathType Leaf)) { Fail "${section}: release key $key is missing" }
    $keyring = Join-Path ([IO.Path]::GetTempPath()) ("neura-signatures-" + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $keyring | Out-Null
    try {
        $gpgHome = Gpg-Path $keyring
        # --batch --no-tty: gpg never prompts; --no-autostart: it starts no agent; no keyserver is contacted
        # (--no-auto-key-retrieve), and its standard input is at end-of-file (Invoke-Step).
        $gpgLog = Join-Path $keyring 'gpg.log'
        Invoke-Step "${section}: gpg --import" $gpg @('--no-options', '--homedir', $gpgHome, '--batch', '--no-tty',
            '--no-autostart', '--no-auto-key-retrieve', '--quiet', '--import', (Gpg-Path $key)) $gpgLog 2
        Invoke-Step "${section}: gpg --verify" $gpg @('--no-options', '--homedir', $gpgHome, '--batch', '--no-tty',
            '--no-autostart', '--no-auto-key-retrieve', '--trust-model', 'always', '--status-fd', '1', '--verify',
            (Gpg-Path $signature), (Gpg-Path $archive)) $gpgLog 2
        $status = Get-Content -LiteralPath $gpgLog
        $valid = 0
        $pinned = 0
        foreach ($line in $status) {
            $fields = $line -split ' '
            if ($fields.Count -ge 12 -and $fields[0] -eq '[GNUPG:]' -and $fields[1] -eq 'VALIDSIG') {
                $valid++
                if ($fields[2] -eq $signer -and $fields[11] -eq $primary) { $pinned++ }
            }
        }
        if ($valid -ne 1 -or $pinned -ne 1) {
            Fail "${section}: signature for $(Split-Path -Leaf $archive) must match primary $primary and signing subkey $signer"
        }
        Write-Host "${section}: $(Split-Path -Leaf $archive) signature is verified (primary $primary, signing subkey $signer)"
    } finally {
        Remove-Item -Recurse -Force -LiteralPath $keyring -ErrorAction SilentlyContinue
    }
}

function Download([string] $section, [string] $url, [string] $destination) {
    Write-Host "${section}: downloading $url"
    $temporary = "$destination.partial"
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest -Uri $url -OutFile $temporary -UseBasicParsing -MaximumRedirection 5 -TimeoutSec 300
    Move-Item -Force -LiteralPath $temporary -Destination $destination
}

# The archive of SECTION in the download directory, checked against the lock's SHA-256. Downloads only with -Fetch.
function Stage-Archive([string] $section) {
    $url = Lock-Value $section 'source'
    $expected = Lock-Value $section 'sha256'
    if ($expected -notmatch '^[0-9a-f]{64}$') { Fail "${section}: the lock's sha256 is '$expected', not a SHA-256 digest" }
    $archive = Join-Path $Downloads (Split-Path -Leaf $url)
    if (-not (Test-Path $archive -PathType Leaf) -or (Sha256 $archive) -ne $expected) {
        if (-not $Fetch) { Fail "${section}: $(Split-Path -Leaf $archive) is missing or not the locked archive; run with -Fetch first (this step never downloads)" }
        Download $section $url $archive
        $actual = Sha256 $archive
        if ($actual -ne $expected) { Remove-Item -Force -LiteralPath $archive; Fail "$url has SHA-256 $actual; the lock pins $expected" }
    }
    Write-Host "${section}: $(Split-Path -Leaf $archive) is verified (SHA-256 $expected)"
    return $archive
}

# The archive and signature of SECTION in the download directory, verified. Downloads only with -Fetch.
function Stage([string] $section) {
    $archive = Stage-Archive $section
    $signatureUrl = Lock-Value $section 'signature'
    $signature = Join-Path $Downloads (Split-Path -Leaf $signatureUrl)
    if (-not (Test-Path $signature -PathType Leaf)) {
        if (-not $Fetch) { Fail "${section}: the signature $(Split-Path -Leaf $signature) is missing; run with -Fetch first" }
        Download $section $signatureUrl $signature
    }
    Verify-Signature $section $signature $archive
    return $archive
}

$opensslArchive = Stage 'openssl'
$nghttp2Archive = Stage 'nghttp2'
# No signature is pinned for NASM's archive: the lock's SHA-256 is its check.
$nasmArchive = Stage-Archive 'nasm'
if ($Fetch) {
    Write-Host "The pinned archives and signatures are in $Downloads and verified."
    exit 0
}
if (-not $Prefix) { Fail 'usage: build-server-components.ps1 -Downloads DIR [-Jobs N] PREFIX' }

foreach ($tool in 'cl', 'link', 'nmake', 'perl', 'cmake') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { Fail "$tool is required (run in a Visual Studio x64 developer environment)" }
}
$tar = Find-Tool 'tar' @("$gitUsr\tar.exe")
if (-not $tar) { Fail 'tar is required' }

New-Item -ItemType Directory -Force -Path $Prefix | Out-Null
$Prefix = (Resolve-Path -LiteralPath $Prefix).Path
$work = Join-Path $Prefix 'work'
foreach ($old in $work, "$Prefix\openssl", "$Prefix\nghttp2", "$Prefix\licenses", "$Prefix\components.txt") {
    if (Test-Path $old) { Remove-Item -Recurse -Force -LiteralPath $old }
}
New-Item -ItemType Directory -Path $work, "$Prefix\licenses" | Out-Null

# Copies the licence the lock names out of the unpacked source, after checking its digest.
function Licence([string] $section, [string] $destination) {
    $path = Join-Path $work (Lock-Value $section 'license_path')
    $expected = Lock-Value $section 'license_sha256'
    if (-not (Test-Path $path -PathType Leaf)) { Fail "$path is missing" }
    $actual = Sha256 $path
    if ($actual -ne $expected) { Fail "$path has SHA-256 $actual; the lock pins $expected" }
    Copy-Item -LiteralPath $path -Destination (Join-Path "$Prefix\licenses" $destination)
}

$opensslVersion = Lock-Value 'openssl' 'version'
$nghttp2Version = Lock-Value 'nghttp2' 'version'
$nasmVersion = Lock-Value 'nasm' 'version'

# NASM: the locked archive's nasm.exe, first on PATH, so OpenSSL's configure (which runs "nasm -v") and its makefile
# (AS=nasm) find it and no other.
Expand-Archive -LiteralPath $nasmArchive -DestinationPath "$work\nasm"
$unpacked = @(Get-ChildItem -LiteralPath "$work\nasm" -Recurse -File -Filter 'nasm.exe')
if ($unpacked.Count -ne 1) { Fail "the NASM archive holds $($unpacked.Count) nasm.exe files, not one" }
$nasm = $unpacked[0].FullName
$env:PATH = "$(Split-Path -Parent $nasm);$env:PATH"
$found = (Get-Command nasm -CommandType Application | Select-Object -First 1).Source
if ($found -ne $nasm) { Fail "nasm resolves to $found, not the locked $nasm" }
Invoke-Step 'nasm: version' $nasm @('-v') "$work\nasm-version.log" 2
$reported = Get-Content -LiteralPath "$work\nasm-version.log" -TotalCount 1
if ($reported -notmatch "^NASM version $([regex]::Escape($nasmVersion))( |$)") { Fail "nasm reports '$reported', not $nasmVersion" }

# OpenSSL: static libraries and the command-line tool (the TLS tests make their certificates with it), no loadable
# modules, no tests or documentation. With no-shared, OpenSSL 4.1's VC targets compile the libraries with /MT /Zl
# and the tools with /MT (Configurations/10-main.conf), which matches Neura's static runtime. The prefix is fixed so
# no build path is compiled in; the
# files are installed under PREFIX\openssl through DESTDIR, which OpenSSL's Windows makefile applies without the
# prefix's drive letter.
Write-Host "openssl: building $opensslVersion (NASM $nasmVersion)"
$perl = (Get-Command perl).Source
$nmake = (Get-Command nmake).Source
$cmake = (Get-Command cmake).Source
Invoke-Step 'openssl: unpack' $tar @('-xzf', $opensslArchive, '-C', $work) "$work\openssl-unpack.log" 10
$opensslSource = "$work\openssl-$opensslVersion"
$configure = @('Configure', 'VC-WIN64A', '--prefix=C:\neura-openssl', '--openssldir=C:\Program Files\Common Files\SSL',
    'no-shared', 'no-module', 'no-tests', 'no-docs')
Invoke-Step 'openssl: configure' $perl $configure "$work\openssl-configure.log" 15 $opensslSource
if (-not (Select-String -LiteralPath "$opensslSource\makefile" -Pattern '^AS="nasm"$' -Quiet)) {
    Fail "OpenSSL's makefile does not assemble with NASM (no AS=`"nasm`" line in $opensslSource\makefile)"
}
Invoke-Step 'openssl: build' $nmake @('/nologo') "$work\openssl-build.log" 45 $opensslSource
Invoke-Step 'openssl: install' $nmake @('/nologo', 'install_sw', "DESTDIR=$work\openssl-root") "$work\openssl-install.log" 10 $opensslSource
$installed = Join-Path $work 'openssl-root\neura-openssl'
if (-not (Test-Path $installed)) { Fail "the OpenSSL install is not under $installed" }
Move-Item -LiteralPath $installed -Destination "$Prefix\openssl"
Invoke-Step 'openssl: version' "$Prefix\openssl\bin\openssl.exe" @('version') "$work\openssl-version.log" 2
$built = ((Get-Content -LiteralPath "$work\openssl-version.log" -TotalCount 1) -split ' ')[1]
if ($built -ne $opensslVersion) { Fail "the OpenSSL build reports $built, not $opensslVersion" }
Licence 'openssl' 'openssl-LICENSE.txt'

# The assembler paths are in the built library: libcrypto.lib's symbol index must list the AES-NI routines
# (aesni-x86_64, aesni-gcm-x86_64) and the CLMUL GHASH routines (ghash-x86_64). A no-asm build has none of them.
$dumpbin = (Get-Command dumpbin -ErrorAction SilentlyContinue)
if (-not $dumpbin) { Fail 'dumpbin is required (run in a Visual Studio x64 developer environment)' }
Invoke-Step 'openssl: symbols' $dumpbin.Source @('/nologo', '/linkermember:1', "$Prefix\openssl\lib\libcrypto.lib") "$work\openssl-symbols.log" 5
$symbols = Get-Content -LiteralPath "$work\openssl-symbols.log"
$routines = @('aesni_encrypt', 'aesni_cbc_encrypt', 'aesni_gcm_encrypt', 'gcm_init_clmul', 'gcm_gmult_clmul')
$missing = @($routines | Where-Object { $name = $_; -not ($symbols | Where-Object { $_ -match "\s$([regex]::Escape($name))$" }) })
if ($missing.Count -gt 0) { Fail "the built libcrypto.lib has no $($missing -join ', '): it was not assembled with AES-NI and CLMUL" }
Write-Host "openssl: libcrypto.lib has the AES-NI and CLMUL routines ($($routines -join ', '))"

# nghttp2: the library only, static, with the static runtime. Its consumers define NGHTTP2_STATICLIB
# (cmake/windows/server-components.cmake), which the header needs to drop dllimport.
Write-Host "nghttp2: building $nghttp2Version"
# CMake's own tar reads the .tar.xz (libarchive with liblzma), so no external decompressor is started over pipes.
Invoke-Step 'nghttp2: unpack' $cmake @('-E', 'tar', 'xf', $nghttp2Archive) "$work\nghttp2-unpack.log" 10 $work
$generator = if (Get-Command ninja -ErrorAction SilentlyContinue) { 'Ninja' } else { 'NMake Makefiles' }
# The compiler is named, as the windows-msvc presets name it, so a MinGW gcc on the runner's PATH (C:\mingw64\bin,
# Strawberry Perl's C toolchain) cannot be chosen by CMake's search (a precaution; not shown to be a cause).
Invoke-Step 'nghttp2: configure' $cmake @('-S', "$work\nghttp2-$nghttp2Version", '-B', "$work\nghttp2-build",
    '-G', $generator, '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_C_COMPILER=cl', '-DCMAKE_CXX_COMPILER=cl',
    "-DCMAKE_INSTALL_PREFIX=$Prefix\nghttp2", '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded', '-DENABLE_LIB_ONLY=ON', '-DBUILD_SHARED_LIBS=OFF',
    '-DBUILD_STATIC_LIBS=ON', '-DBUILD_TESTING=OFF', '-DENABLE_DOC=OFF') "$work\nghttp2-configure.log" 15
Invoke-Step 'nghttp2: build' $cmake @('--build', "$work\nghttp2-build", '--parallel', "$Jobs") "$work\nghttp2-build.log" 20
Invoke-Step 'nghttp2: install' $cmake @('--install', "$work\nghttp2-build") "$work\nghttp2-install.log" 5
foreach ($extra in "$Prefix\nghttp2\share", "$Prefix\nghttp2\bin", "$Prefix\nghttp2\lib\pkgconfig", "$Prefix\nghttp2\lib\cmake") {
    if (Test-Path $extra) { Remove-Item -Recurse -Force -LiteralPath $extra }
}
$version = Select-String -LiteralPath "$Prefix\nghttp2\include\nghttp2\nghttp2ver.h" -Pattern "^#define NGHTTP2_VERSION `"$([regex]::Escape($nghttp2Version))`""
if (-not $version) { Fail "the nghttp2 build is not $nghttp2Version" }
if (-not (Test-Path "$Prefix\nghttp2\lib\nghttp2.lib" -PathType Leaf)) { Fail "the nghttp2 install has no lib\nghttp2.lib" }
Licence 'nghttp2' 'nghttp2-COPYING'

# The compiler's file version, read without running it (cl with no arguments prints its banner and usage).
$compiler = 'cl ' + (Get-Item -LiteralPath (Get-Command cl).Source).VersionInfo.FileVersion
@(
    "openssl $opensslVersion $(Lock-Value 'openssl' 'sha256')",
    "openssl-assembler nasm $nasmVersion $(Lock-Value 'nasm' 'sha256')",
    "nghttp2 $nghttp2Version $(Lock-Value 'nghttp2' 'sha256')",
    "runtime /MT",
    "cc $compiler"
) | Set-Content -LiteralPath "$Prefix\components.txt" -Encoding utf8
Remove-Item -Recurse -Force -LiteralPath $work
Get-Content -LiteralPath "$Prefix\components.txt" | Write-Host
if ($env:GITHUB_STEP_SUMMARY) {
    "Server components: OpenSSL $opensslVersion (NASM $nasmVersion; AES-NI and CLMUL present), nghttp2 $nghttp2Version, static runtime /MT" |
        Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY
}
