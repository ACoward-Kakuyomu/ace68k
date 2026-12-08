param(
    [Parameter(Mandatory)][string]$Tag,
    [Parameter(Mandatory)][string]$Commit,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
if ($Tag -cnotmatch '\Av[0-9]+\.[0-9]+\.[0-9]+\z') {
    throw "Invalid release tag '$Tag'. Expected vX.Y.Z."
}
$version = $Tag.Substring(1)
$packageName = "ace68k-$version-windows-x64"
$zipName = "$packageName.zip"
$checksumName = "$zipName.sha256"

$runs = @(gh api --method GET --paginate "repos/$env:GH_REPO/actions/workflows/windows.yml/runs" `
    -f event=push -f status=success -f "head_sha=$Commit" -f per_page=100 --jq '.workflow_runs[].id')
if ($LASTEXITCODE -ne 0) {
    throw "Could not query Windows CI for commit $Commit."
}
if (!$runs.Count) {
    throw "No successful Windows x64 branch CI run for commit $Commit."
}

$package = $null
foreach ($run in $runs) {
    $candidate = Join-Path $Destination $run
    gh run download $run --name ace68k-windows-x64 --dir $candidate
    if ($LASTEXITCODE -eq 0 -and (Test-Path -LiteralPath "$candidate/$zipName" -PathType Leaf) -and
        (Test-Path -LiteralPath "$candidate/$checksumName" -PathType Leaf)) {
        $package = $candidate
        Write-Host "Using Windows x64 CI run $run for commit $Commit."
        break
    }
}
if (!$package) {
    throw "No available CI artifact for $Commit contains $zipName and $checksumName."
}

$zip = Join-Path $package $zipName
$checksum = Join-Path $package $checksumName
$checksumLine = Get-Content -LiteralPath $checksum -Raw
if ($checksumLine -cnotmatch "\A([0-9a-fA-F]{64})  $([regex]::Escape($zipName))(?:\r?\n)?\z" -or
    (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $Matches[1]) {
    throw "The SHA-256 file does not match $zipName."
}

$archive = [IO.Compression.ZipFile]::OpenRead($zip)
try {
    $entry = $archive.GetEntry("$packageName/ace68k.exe")
    if (!$entry) {
        throw "Missing ace68k.exe in $zipName."
    }
    $exe = Join-Path $package 'ace68k.exe'
    [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $exe)
} finally {
    $archive.Dispose()
}
$actualVersion = (Get-Item -LiteralPath $exe).VersionInfo.ProductVersion
if ($actualVersion -cne $version) {
    throw "ace68k.exe ProductVersion '$actualVersion' does not match $Tag."
}

$notes = Join-Path $PSScriptRoot "../release-notes/$Tag.md"
if (!(Test-Path -LiteralPath $notes -PathType Leaf)) {
    $notes = Join-Path $PSScriptRoot '../release-notes/default.md'
}
gh release create $Tag $zip $checksum --verify-tag --title "ace68k $Tag" --notes-file $notes
if ($LASTEXITCODE -ne 0) {
    throw "Could not publish $Tag on GitHub Releases."
}
