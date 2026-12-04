$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$vcpkgRoot = Join-Path $PSScriptRoot '../vcpkg'
$metadata = ConvertFrom-StringData (Get-Content (Join-Path $vcpkgRoot 'scripts/vcpkg-tool-metadata.txt') -Raw)
$release = $metadata.VCPKG_TOOL_RELEASE_TAG
if ($release -notmatch '^\d{4}-\d{2}-\d{2}$') {
    throw "Invalid pinned vcpkg tool release: $release"
}

$executable = Join-Path $vcpkgRoot 'vcpkg.exe'
$download = "$executable.download"
try {
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        # A fresh URL avoids reusing a cached, expired GitHub release redirect.
        $nonce = [Guid]::NewGuid().ToString('N')
        $url = "https://github.com/microsoft/vcpkg-tool/releases/download/$release/vcpkg.exe?bootstrap=$nonce"
        Write-Host "Downloading pinned vcpkg $release (attempt $attempt/3)"
        & curl.exe --disable --fail --location --silent --show-error `
            --connect-timeout 30 --max-time 120 --header 'Cache-Control: no-cache' `
            --output $download $url
        if ($LASTEXITCODE -eq 0) {
            Move-Item -LiteralPath $download -Destination $executable -Force
            break
        }
        if ($attempt -eq 3) {
            throw "Downloading pinned vcpkg $release failed after $attempt attempts (curl exit code $LASTEXITCODE)"
        }
        Write-Warning "vcpkg download failed (curl exit code $LASTEXITCODE); retrying with a fresh URL"
        Start-Sleep -Seconds 5
    }
} finally {
    if (Test-Path -LiteralPath $download) {
        Remove-Item -LiteralPath $download -Force
    }
}

Set-Content -LiteralPath (Join-Path $vcpkgRoot 'vcpkg.disable-metrics') -Value '' -Force
& $executable version --disable-metrics
if ($LASTEXITCODE -ne 0) {
    throw "Pinned vcpkg $release failed to start (exit code $LASTEXITCODE)"
}
