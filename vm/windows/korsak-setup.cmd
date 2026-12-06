@echo off
setlocal
set "evidence=%SystemDrive%\Korsak"
if not exist "%evidence%" mkdir "%evidence%"
echo %DATE% %TIME% FirstLogonCommands started > "%evidence%\setup.log"
for %%i in (D E F G H I J K L M N O P Q R S T U V W Y Z) do (
    if exist "%%i:\guest-agent\qemu-ga-x86_64.msi" set "virtio=%%i:"
)
if not defined virtio (
    echo virtio-win CD not found >> "%evidence%\setup.log"
    exit /b 1
)
pnputil /add-driver "%virtio%\vioserial\2k22\amd64\vioser.inf" /install >> "%evidence%\setup.log" 2>&1
pnputil /add-driver "%virtio%\NetKVM\2k22\amd64\netkvm.inf" /install >> "%evidence%\setup.log" 2>&1
msiexec /i "%virtio%\guest-agent\qemu-ga-x86_64.msi" /qn /norestart /l*v "%evidence%\qemu-ga-install.log"
echo msiexec exit %ERRORLEVEL% >> "%evidence%\setup.log"
sc start QEMU-GA >> "%evidence%\setup.log" 2>&1
powercfg /change standby-timeout-ac 0 >> "%evidence%\setup.log" 2>&1
start "" /b powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0korsak-ssh.ps1"
