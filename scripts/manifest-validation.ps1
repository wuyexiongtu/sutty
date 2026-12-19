function Test-SuttyManifestXml {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [string] $Xml,

        [Parameter(Mandatory = $true)]
        [string] $Source
    )

    $document = [System.Xml.XmlDocument]::new()
    $document.XmlResolver = $null
    try {
        $document.LoadXml($Xml)
    } catch {
        throw "manifest XML parse failed for $Source`: $($_.Exception.Message)"
    }

    $namespaces = [System.Xml.XmlNamespaceManager]::new($document.NameTable)
    $namespaces.AddNamespace('asmv1', 'urn:schemas-microsoft-com:asm.v1')
    $namespaces.AddNamespace('asmv3', 'urn:schemas-microsoft-com:asm.v3')
    $namespaces.AddNamespace('compat', 'urn:schemas-microsoft-com:compatibility.v1')
    $namespaces.AddNamespace('smi', 'http://schemas.microsoft.com/SMI/2005/WindowsSettings')

    $dpi_nodes = $document.SelectNodes(
        '/asmv1:assembly/asmv3:application/asmv3:windowsSettings/smi:dpiAware',
        $namespaces)
    $dpi_count = if ($null -eq $dpi_nodes) { 0 } else { $dpi_nodes.Count }
    if ($dpi_count -ne 1) {
        throw "manifest dpiAware element count=$dpi_count expected=1 in $Source"
    }
    $dpi_text = $dpi_nodes[0].InnerText
    if ($dpi_text -ne 'true') {
        throw "manifest dpiAware text='$dpi_text' expected='true' in $Source"
    }

    $supported_nodes = $document.SelectNodes(
        '/asmv1:assembly/compat:compatibility/compat:application/compat:supportedOS',
        $namespaces)
    $supported_count = if ($null -eq $supported_nodes) { 0 } else { $supported_nodes.Count }
    if ($supported_count -ne 1) {
        throw "manifest supportedOS element count=$supported_count expected=1 in $Source"
    }
    $supported_id = $supported_nodes[0].GetAttribute('Id')
    $expected_guid = '{35138b9a-5d96-4fbd-8e2d-a2440225f93a}'
    if ($supported_id -ne $expected_guid) {
        throw "manifest supportedOS Id='$supported_id' expected='$expected_guid' in $Source"
    }

    return $true
}
