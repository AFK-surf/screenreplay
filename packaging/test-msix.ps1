param(
    [Parameter(Mandatory)][string]$PackagePath,
    [Parameter(Mandatory)][string]$ExpectedVersion,
    [string]$ExpectedIdentityName = 'pengx17.ScreenReplay',
    [string]$ExpectedPublisher = 'CN=0A62AE73-FF5C-4B40-9E2B-F24486072C86'
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem

$resolved = (Resolve-Path -LiteralPath $PackagePath).Path
$zip = [System.IO.Compression.ZipFile]::OpenRead($resolved)
try {
    $entries = @{}
    foreach ($entry in $zip.Entries) {
        $entries[$entry.FullName.Replace('\', '/')] = $entry
    }

    foreach ($required in @('AppxManifest.xml', 'ScreenReplay.exe', 'ScreenReplayViewer.exe', 'build.txt', 'Assets/StoreLogo.png')) {
        if (-not $entries.ContainsKey($required) -or $entries[$required].Length -le 0) {
            throw "MSIX is missing required non-empty entry '$required'."
        }
    }

    $pdbs = @($entries.Keys | Where-Object { $_ -like '*.pdb' })
    if ($pdbs.Count -gt 0) {
        throw "MSIX must not bundle private PDB files: $($pdbs -join ', ')"
    }

    $manifestReader = [System.IO.StreamReader]::new($entries['AppxManifest.xml'].Open())
    try { [xml]$manifest = $manifestReader.ReadToEnd() } finally { $manifestReader.Dispose() }

    $ns = [System.Xml.XmlNamespaceManager]::new($manifest.NameTable)
    $ns.AddNamespace('f', 'http://schemas.microsoft.com/appx/manifest/foundation/windows10')
    $ns.AddNamespace('uap11', 'http://schemas.microsoft.com/appx/manifest/uap/windows10/11')
    $ns.AddNamespace('rescap', 'http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities')

    $identity = $manifest.SelectSingleNode('/f:Package/f:Identity', $ns)
    if (-not $identity) { throw 'AppxManifest.xml has no Identity element.' }
    if ($identity.GetAttribute('Name') -ne $ExpectedIdentityName) { throw "Unexpected Identity Name: $($identity.GetAttribute('Name'))" }
    if ($identity.GetAttribute('Publisher') -ne $ExpectedPublisher) { throw "Unexpected Publisher: $($identity.GetAttribute('Publisher'))" }
    if ($identity.GetAttribute('Version') -ne $ExpectedVersion) { throw "Unexpected Version: $($identity.GetAttribute('Version')) (expected $ExpectedVersion)" }
    if ($identity.GetAttribute('ProcessorArchitecture') -ne 'x64') { throw "Unexpected Architecture: $($identity.GetAttribute('ProcessorArchitecture'))" }

    $rescaps = @($manifest.SelectNodes('/f:Package/f:Capabilities/rescap:Capability', $ns) | ForEach-Object { $_.GetAttribute('Name') })
    $uap11Caps = @($manifest.SelectNodes('/f:Package/f:Capabilities/uap11:Capability', $ns) | ForEach-Object { $_.GetAttribute('Name') })

    # graphicsCapture* under rescap triggers manual Store rejection (10.6.3); they must stay uap11.
    foreach ($cap in @('graphicsCaptureProgrammatic', 'graphicsCaptureWithoutBorder')) {
        if ($rescaps -contains $cap) { throw "Forbidden rescap capability '$cap' (must be uap11:Capability)." }
        if ($uap11Caps -notcontains $cap) { throw "Missing uap11 capability '$cap'." }
    }
    if ($rescaps -notcontains 'runFullTrust') { throw 'Missing required rescap runFullTrust.' }

    $buildReader = [System.IO.StreamReader]::new($entries['build.txt'].Open())
    try { $buildTxt = $buildReader.ReadToEnd().Trim() } finally { $buildReader.Dispose() }
    if (-not $buildTxt.StartsWith("$ExpectedVersion ")) {
        throw "build.txt '$buildTxt' does not match expected version '$ExpectedVersion'."
    }

    $sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $resolved).Hash
    [pscustomobject]@{
        passed = $true
        packagePath = $resolved
        bytes = (Get-Item -LiteralPath $resolved).Length
        sha256 = $sha256
        version = $ExpectedVersion
        build = $buildTxt
        uap11Capabilities = $uap11Caps
        rescapCapabilities = $rescaps
    } | ConvertTo-Json -Depth 6
}
finally {
    $zip.Dispose()
}
