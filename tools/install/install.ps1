& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol =
        [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $repo = 'rodrigonso/clippi'
    $platform = 'Windows-x86_64'
    $installDir = $env:CLIPPI_INSTALL_DIR
    if (-not $installDir) { $installDir = Join-Path $env:LOCALAPPDATA 'Programs\clippi' }
    $installDir = [IO.Path]::GetFullPath($installDir)
    $bin = Join-Path $installDir 'bin'
    $exe = Join-Path $bin 'clippi.exe'
    $version = "$env:CLIPPI_INSTALL_VERSION" -replace '^v', ''
    $archive = $env:CLIPPI_INSTALL_ARCHIVE

    if ($archive) {
        $archive = (Resolve-Path -LiteralPath $archive).Path
        $name = Split-Path -Leaf $archive
        if ($name -notmatch "^clippi-(\d+\.\d+\.\d+)-$platform\.zip$") {
            throw "Unexpected archive name: $name"
        }
        $version = $Matches[1]
    } elseif (-not $version) {
        $latest = Invoke-RestMethod -Uri "https://api.github.com/repos/$repo/releases?per_page=1" `
            -Headers @{ 'User-Agent' = 'clippi-installer'; Accept = 'application/vnd.github+json' } |
            Select-Object -First 1
        if (-not $latest) { throw 'No Clippi release has been published yet.' }
        $version = $latest.tag_name -replace '^v', ''
    }
    if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "Invalid version: $version" }

    if (Test-Path -LiteralPath $exe) {
        $installed = try { (& $exe --version 2>$null) -join '' } catch { '' }
        if ($installed -eq "clippi $version") {
            Write-Host "Clippi $version is already installed in $installDir."
            return
        }
    }

    $work = Join-Path ([IO.Path]::GetTempPath()) ('clippi-install-' + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $name = "clippi-$version-$platform.zip"
        if (-not $archive) {
            $base = "https://github.com/$repo/releases/download/v$version"
            $archive = Join-Path $work $name
            Write-Host "Downloading Clippi $version..."
            Invoke-WebRequest -UseBasicParsing -Uri "$base/$name" -OutFile $archive
            Invoke-WebRequest -UseBasicParsing -Uri "$base/$name.sha256" -OutFile "$archive.sha256"
        }

        $sidecar = (Get-Content -LiteralPath "$archive.sha256" -Raw).Trim()
        if ($sidecar -notmatch '^([0-9a-f]{64})  (\S+)$' -or $Matches[2] -ne $name) {
            throw "Invalid checksum file for $name"
        }
        $expected = $Matches[1]
        $sha = [Security.Cryptography.SHA256]::Create()
        $stream = [IO.File]::OpenRead($archive)
        try { $actual = -join ($sha.ComputeHash($stream) | ForEach-Object { $_.ToString('x2') }) }
        finally { $stream.Dispose(); $sha.Dispose() }
        if ($actual -ne $expected) { throw "Checksum mismatch for $name" }

        $extracted = Join-Path $work 'extracted'
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [IO.Compression.ZipFile]::ExtractToDirectory($archive, $extracted)
        $staged = Join-Path $extracted "clippi-$version-$platform"
        if (-not (Test-Path -LiteralPath (Join-Path $staged 'bin\clippi.exe') -PathType Leaf)) {
            throw "$name does not contain bin\clippi.exe"
        }

        New-Item -ItemType Directory -Force -Path $bin, (Join-Path $installDir 'share') | Out-Null
        $share = Join-Path $installDir 'share\clippi'
        if (Test-Path -LiteralPath $share) { Remove-Item -LiteralPath $share -Recurse -Force }
        Get-ChildItem -LiteralPath $bin -Filter 'clippi.exe.old-*' |
            Remove-Item -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $exe) {
            Move-Item -LiteralPath $exe -Destination "$exe.old-$([Guid]::NewGuid().ToString('N'))"
        }
        Copy-Item -LiteralPath (Join-Path $staged 'bin\clippi.exe') -Destination $exe
        Copy-Item -LiteralPath (Join-Path $staged 'share\clippi') -Destination $share -Recurse
    } finally {
        Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
    }

    if ($env:CLIPPI_NO_MODIFY_PATH -ne '1') {
        $key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $true)
        try {
            $userPath = [string]$key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
            $entries = @($userPath -split ';' | Where-Object { $_ })
            if ($entries -notcontains $bin) {
                $key.SetValue('Path', (($entries + $bin) -join ';'), 'ExpandString')
                [Environment]::SetEnvironmentVariable('CLIPPI_INSTALL_REFRESH', '1', 'User')
                [Environment]::SetEnvironmentVariable('CLIPPI_INSTALL_REFRESH', $null, 'User')
                Write-Host "Added $bin to your user PATH."
            }
        } finally {
            $key.Close()
        }
        if (($env:Path -split ';') -notcontains $bin) { $env:Path = "$env:Path;$bin" }
    }

    Write-Host "Installed Clippi $version to $installDir. Run 'clippi' from your project directory."
}
