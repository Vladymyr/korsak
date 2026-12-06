$ErrorActionPreference = 'Stop'
$log = "$env:SystemDrive\Korsak\ssh-setup.log"
Start-Transcript -Path $log
try {
    $capability = 'OpenSSH.Server~~~~0.0.1.0'
    if ((Get-WindowsCapability -Online -Name $capability).State -ne 'Installed') {
        Add-WindowsCapability -Online -Name $capability
    }
    Set-Service sshd -StartupType Automatic
    Start-Service sshd
} catch {
    Write-Output $_
    exit 1
} finally {
    Stop-Transcript
}
