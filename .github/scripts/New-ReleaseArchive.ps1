param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [Parameter(Mandatory)][string]$Destination
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$build = (Resolve-Path -LiteralPath $BuildDirectory).Path
$version = (Get-Item -LiteralPath (Join-Path $build 'ace68k.exe')).VersionInfo.ProductVersion
if ($version -cnotmatch '^\d+\.\d+\.\d+$') {
    throw "Unexpected ace68k.exe version: $version"
}

$files = [ordered]@{
    'ace68k.exe'                      = Join-Path $build 'ace68k.exe'
    'SDL3.dll'                        = Join-Path $build 'SDL3.dll'
    'SDL3-LICENSE.txt'                = Join-Path $build 'SDL3-LICENSE.txt'
    'README.md'                       = Join-Path $source 'README.md'
    'LICENSE'                         = Join-Path $source 'LICENSE'
    'THIRD_PARTY_NOTICES.md'          = Join-Path $source 'THIRD_PARTY_NOTICES.md'
    'docs/USAGE.md'                   = Join-Path $source 'docs/USAGE.md'
    'docs/BUILD.md'                   = Join-Path $source 'docs/BUILD.md'
    'third_party/ymfm/LICENSE'        = Join-Path $source 'third_party/ymfm/LICENSE'
    'third_party/nlohmann/LICENSE.MIT' = Join-Path $source 'third_party/nlohmann/LICENSE.MIT'
}
foreach ($file in $files.Values) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "Missing package file: $file"
    }
}

$directory = (New-Item -ItemType Directory -Path $Destination -Force).FullName
$name = "ace68k-$version-windows-x64"
$zip = Join-Path $directory "$name.zip"
$checksum = "$zip.sha256"
if ((Test-Path -LiteralPath $zip) -or (Test-Path -LiteralPath $checksum)) {
    throw "The ZIP or its checksum already exists in $directory"
}

$archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($file in $files.GetEnumerator()) {
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.Value, "$name/$($file.Key)")
    }
} finally {
    $archive.Dispose()
}
$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText($checksum, "$hash  $name.zip" + [char]10)
Get-Item -LiteralPath $zip, $checksum
