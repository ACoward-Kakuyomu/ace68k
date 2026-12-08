param(
    [Parameter(Mandatory)][string]$Destination,
    [string]$Archive
)

$ErrorActionPreference = 'Stop'
$version = '3.4.20'
$name = "SDL3-devel-$version-VC.zip"
$expected = '1ec3009655ee37b1f73e52b3b120acc5afd8abaf9532f3303b1bf1dfe91b5969'

$directory = (New-Item -ItemType Directory -Path $Destination -Force).FullName
if (!$Archive) {
    $Archive = Join-Path $directory $name
    Invoke-WebRequest "https://github.com/libsdl-org/SDL/releases/download/release-$version/$name" -OutFile $Archive
}
if ((Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash -ne $expected) {
    throw "Unexpected SHA-256 for $Archive"
}
Expand-Archive -LiteralPath $Archive -DestinationPath $directory -Force
(Resolve-Path -LiteralPath (Join-Path $directory "SDL3-$version/cmake")).Path
