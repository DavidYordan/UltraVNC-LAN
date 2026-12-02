[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$UpstreamZip,
    [Parameter(Mandatory)] [string]$PayloadDir,
    [Parameter(Mandatory)] [ValidateSet('x64', 'x86')] [string]$TargetArch
)

$ErrorActionPreference = 'Stop'
$archivePath = (Resolve-Path -LiteralPath $UpstreamZip).Path
$destination = (Resolve-Path -LiteralPath $PayloadDir).Path
# UltraVNC_1832.zip from the release page for UltraVNC 1.8.3.2.
$expected = '8984E920169238DE2A878CA3AF71B7B8AC4FEB3BBE295916DCD3FF1219456AAD'
$dll = if ($TargetArch -eq 'x64') { 'ddengine64.dll' } else { 'ddengine.dll' }

Add-Type -AssemblyName System.IO.Compression
$stream = [IO.File]::Open($archivePath, 'Open', 'Read', 'Read')
try {
    if ((Get-FileHash -InputStream $stream).Hash -ne $expected) { throw 'The upstream ZIP SHA-256 did not match.' }
    $stream.Position = 0
    $archive = [IO.Compression.ZipArchive]::new($stream, 'Read', $true)
    try {
        $entry = $archive.GetEntry("$TargetArch/$dll")
        if (!$entry) { throw "Missing Desktop Duplication DLL for $TargetArch." }
        $temporary = Join-Path $destination ('.' + [guid]::NewGuid().ToString('N') + '.dll')
        $source = $entry.Open()
        try {
            $output = [IO.File]::Open($temporary, 'CreateNew', 'Write', 'None')
            try { $source.CopyTo($output) } finally { $output.Dispose() }
        } finally { $source.Dispose() }

        $signature = Get-AuthenticodeSignature -LiteralPath $temporary
        if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch '^CN=uvnc bvba,') {
            throw 'Invalid signature on the Desktop Duplication DLL.'
        }
        Move-Item -LiteralPath $temporary -Destination (Join-Path $destination $dll) -Force
    } finally {
        $archive.Dispose()
        if ($temporary -and (Test-Path -LiteralPath $temporary)) { Remove-Item -LiteralPath $temporary }
    }
} finally { $stream.Dispose() }
