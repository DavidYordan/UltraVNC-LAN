[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidateSet('Stage', 'Commit', 'Rollback')]
    [string]$Action,
    [string]$Package,
    [ValidatePattern('^[0-9a-fA-F]{64}$')]
    [string]$Sha256,
    [guid]$TransactionId,
    [ValidateRange(60, 300)]
    [int]$ConfirmWithinSeconds = 90
)

$ErrorActionPreference = 'Stop'
$service = 'UltraVNC-LAN'
$taskName = 'UltraVNC-LAN-UpdateRollback'
$root = Join-Path $env:ProgramData 'UltraVNC-LAN-Update'
$pending = Join-Path $root 'pending.txt'
$files = 'winvnc.exe', 'vnchooks.dll', 'languages\winvnclang_zh.dll'
$captureDlls = 'ddengine.dll', 'ddengine64.dll'
$system = [Security.Principal.SecurityIdentifier]::new('S-1-5-18')
$admins = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (!$principal.IsInRole($admins) -and $identity.User -ne $system) {
    throw 'Run this command as an administrator.'
}

if (!(Test-Path -LiteralPath $root)) {
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetOwner($admins)
    $acl.SetAccessRuleProtection($true, $false)
    foreach ($sid in $system, $admins) {
        $rule = [Security.AccessControl.FileSystemAccessRule]::new($sid, 'FullControl',
            'ContainerInherit,ObjectInherit', 'None', 'Allow')
        $acl.AddAccessRule($rule)
    }
    [IO.Directory]::CreateDirectory($root, $acl) | Out-Null
}
$directory = Get-Item -LiteralPath $root -Force
$acl = Get-Acl -LiteralPath $root
$owner = $acl.GetOwner([Security.Principal.SecurityIdentifier])
$rules = @($acl.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier]))
if (!$directory.PSIsContainer -or ($directory.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
    !$acl.AreAccessRulesProtected -or $owner -notin @($admins, $system) -or
    $rules.Count -ne 2 -or @($rules | Where-Object {
        $_.IdentityReference -notin @($admins, $system) -or $_.AccessControlType -ne 'Allow' -or
        $_.FileSystemRights -ne 'FullControl' -or $_.InheritanceFlags -ne 'ContainerInherit,ObjectInherit' -or
        $_.PropagationFlags -ne 'None'
    }).Count) {
    throw "The update directory is not protected for administrators and SYSTEM: $root"
}

$lock = [IO.File]::Open((Join-Path $root 'operation.lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $installed = Get-CimInstance Win32_Service -Filter "Name='$service'"
    if ($installed.PathName -notmatch '^"([A-Z]:\\[^"\r\n]+\\UltraVNC-LAN\\winvnc\.exe)" -service$' -or
        $installed.StartName -ne 'LocalSystem') {
        throw 'Expected the installed UltraVNC-LAN service.'
    }
    $server = $Matches[1]
    $app = Split-Path -Parent $server
    $ini = Join-Path $env:ProgramData 'UltraVNC\ultravnc.ini'
    $settings = Get-Content -LiteralPath $ini -Raw
    $port = 5900
    if ($settings -match '(?mi)^PortNumber\s*=\s*(\d+)\s*$' -and [int]$Matches[1]) { $port = [int]$Matches[1] }

    function Get-ServerSockets {
        $serverPids = @(Get-CimInstance Win32_Process -Filter "Name='winvnc.exe'" |
            Where-Object ExecutablePath -eq $server | Select-Object -ExpandProperty ProcessId)
        Get-NetTCPConnection | Where-Object { $_.LocalPort -eq $port -and $_.OwningProcess -in $serverPids }
    }

    function Wait-ForListener {
        $limit = [DateTime]::UtcNow.AddSeconds(20)
        do {
            if ((Get-Service $service).Status -eq 'Running' -and (Get-ServerSockets | Where-Object State -eq 'Listen')) {
                return
            }
            Start-Sleep -Milliseconds 500
        } while ([DateTime]::UtcNow -lt $limit)
        throw "The UltraVNC-LAN listener did not return on TCP $port."
    }

    function Stop-LanService {
        $controller = Get-Service $service
        if ($controller.Status -ne 'Stopped') {
            if ($controller.Status -ne 'StopPending') { $controller.Stop() }
            $controller.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
        }
    }

    function Set-ServerFiles([string]$source, [string]$id, [switch]$Rollback) {
        $candidate = Join-Path (Join-Path $root $id) 'new'
        foreach ($file in ($files + $captureDlls)) {
            $from = Join-Path $source $file
            $to = Join-Path $app $file
            if ($file -in $captureDlls -and !(Test-Path -LiteralPath (Join-Path $candidate $file))) { continue }
            if ($Rollback -and $file -in $captureDlls -and !(Test-Path -LiteralPath $from)) {
                if (Test-Path -LiteralPath $to) { Remove-Item -LiteralPath $to }
                continue
            }
            if ((Test-Path -LiteralPath $to) -and
                (Get-FileHash -LiteralPath $from).Hash -eq (Get-FileHash -LiteralPath $to).Hash) { continue }
            $temporary = "$to.$id.tmp"
            Copy-Item -LiteralPath $from -Destination $temporary -Force
            if (Test-Path -LiteralPath $to) { [IO.File]::Replace($temporary, $to, [NullString]::Value) }
            else { [IO.File]::Move($temporary, $to) }
        }
    }

    function Clear-PendingUpdate {
        Remove-Item -LiteralPath $pending
        Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
    }

    function Restore-PreviousVersion([string]$work, [string]$id) {
        Stop-LanService
        Set-ServerFiles (Join-Path $work 'previous') $id -Rollback
        Start-Service $service
        Wait-ForListener
        Clear-PendingUpdate
        Write-Output "Restored UltraVNC-LAN ($id)."
    }

    if ($Action -ne 'Stage') {
        if (!(Test-Path -LiteralPath $pending) -and $Action -eq 'Rollback') { return }
        $id = $TransactionId.ToString('D')
        if ($TransactionId -eq [guid]::Empty -or (Get-Content -LiteralPath $pending -Raw).Trim() -ne $id) {
            throw 'The update transaction is no longer pending.'
        }
        $work = Join-Path $root $id
        if ($Action -eq 'Rollback') { Restore-PreviousVersion $work $id }
        else {
            Wait-ForListener
            Clear-PendingUpdate
            Write-Output "Committed UltraVNC-LAN ($id)."
        }
        return
    }

    if (!$Package -or !$Sha256) { throw 'Stage requires a server ZIP package and its SHA-256.' }
    if (Test-Path -LiteralPath $pending) { throw 'An update is already pending.' }
    Wait-ForListener
    if (Get-ServerSockets | Where-Object State -in 'Established', 'SynReceived', 'CloseWait') {
        Write-Output 'Update deferred because a VNC connection is active.'
        return
    }

    $id = [guid]::NewGuid().ToString('D')
    $work = Join-Path $root $id
    $previous = Join-Path $work 'previous'
    $new = Join-Path $work 'new'
    [IO.Directory]::CreateDirectory((Join-Path $previous 'languages')) | Out-Null
    [IO.Directory]::CreateDirectory((Join-Path $new 'languages')) | Out-Null
    $zip = Join-Path $work 'server.zip'
    Copy-Item -LiteralPath $Package -Destination $zip
    if ((Get-FileHash -LiteralPath $zip).Hash -ne $Sha256) { throw 'Server package SHA-256 mismatch.' }

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($file in ($files + $captureDlls)) {
            $entries = @($archive.Entries | Where-Object { $_.FullName.Replace('/', '\') -ieq $file })
            if ($file -in $captureDlls -and !$entries.Count) { continue }
            if ($entries.Count -ne 1 -or $entries[0].Length -le 0 -or $entries[0].Length -gt 64MB) {
                throw "Missing or invalid server package file: $file"
            }
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entries[0], (Join-Path $new $file))
            $installedFile = Join-Path $app $file
            if ($file -in $files -or (Test-Path -LiteralPath $installedFile)) {
                Copy-Item -LiteralPath $installedFile -Destination (Join-Path $previous $file)
            }
        }
    } finally { $archive.Dispose() }
    Remove-Item -LiteralPath $zip

    if (Get-ServerSockets | Where-Object State -in 'Established', 'SynReceived', 'CloseWait') {
        Write-Output 'Update deferred because a VNC connection is active.'
        return
    }
    $watchdog = Join-Path $work 'Update-LanServer.ps1'
    Copy-Item -LiteralPath $PSCommandPath -Destination $watchdog
    $arguments = "-NoProfile -NonInteractive -ExecutionPolicy RemoteSigned -File `"$watchdog`" -Action Rollback -TransactionId $id"
    $rollback = New-ScheduledTaskAction -Execute "$PSHOME\powershell.exe" -Argument $arguments
    $triggers = @((New-ScheduledTaskTrigger -Once -At (Get-Date).AddSeconds($ConfirmWithinSeconds)),
        (New-ScheduledTaskTrigger -AtStartup))
    $taskSettings = New-ScheduledTaskSettingsSet -StartWhenAvailable -AllowStartIfOnBatteries `
        -DontStopIfGoingOnBatteries -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1)
    Register-ScheduledTask -TaskName $taskName -Action $rollback -Trigger $triggers -Settings $taskSettings `
        -User 'SYSTEM' -RunLevel Highest -Force | Out-Null

    $marker = Join-Path $work 'pending.txt'
    [IO.File]::WriteAllText($marker, $id)
    [IO.File]::Move($marker, $pending)
    try {
        if (Get-ServerSockets | Where-Object State -in 'Established', 'SynReceived', 'CloseWait') {
            Clear-PendingUpdate
            Write-Output 'Update deferred because a VNC connection is active.'
            return
        }
        Stop-LanService
        Set-ServerFiles $new $id
        Start-Service $service
        Wait-ForListener
    } catch {
        $failure = $_
        Restore-PreviousVersion $work $id
        throw $failure
    }
    Write-Output "TransactionId=$id"
    Write-Output 'Verify an authenticated Viewer connection from the controller, then commit this transaction.'
} finally { $lock.Dispose() }
