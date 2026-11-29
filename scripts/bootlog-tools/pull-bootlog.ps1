# pull-bootlog.ps1 — BootLog 一步取日志+解码
# 前提：设备已手动进入 bootloader 模式（电源键+音量下）
# 用法：powershell -ExecutionPolicy Bypass -File pull-bootlog.ps1

$ErrorActionPreference = 'Stop'
$adb  = 'C:\env\platform-tools_r37.0.1-win\platform-tools\adb.exe'
$fb   = 'C:\env\platform-tools_r37.0.1-win\platform-tools\fastboot.exe'
$twrp = 'D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3\tools\twrp\RE0479boot\boot.img'
$script = 'D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3\mirror\refs\UniXNU-sheng\scripts\read-sheng-log.py'
$outDir = 'bootlog'

Write-Host "=== BootLog 一键取日志 ===" -ForegroundColor Cyan

# 1. Boot TWRP
Write-Host "[1/5] 启动 TWRP..." -ForegroundColor Yellow
& $fb boot $twrp
if ($LASTEXITCODE -ne 0) { Write-Host "fastboot boot 失败，请确认设备在 bootloader 模式" -ForegroundColor Red; exit 1 }

# 2. 等待 ADB
Write-Host "[2/5] 等待 ADB 连接..." -ForegroundColor Yellow
& $adb wait-for-device
# TWRP 启动需要时间，再等几秒
Start-Sleep -Seconds 5

# 3. 提取日志（尾部 32 MiB）
Write-Host "[3/5] 从 UFS 提取日志..." -ForegroundColor Yellow
& $adb shell "dd if=/dev/block/by-name/unixnu bs=4096 skip=12574720 count=8192 of=/tmp/bootlog.bin 2>&1"

# 4. 拉取到主机
Write-Host "[4/5] 拉取日志文件..." -ForegroundColor Yellow
& $adb pull /tmp/bootlog.bin ./bootlog.bin
if (-not (Test-Path 'bootlog.bin')) { Write-Host "bootlog.bin 拉取失败" -ForegroundColor Red; exit 1 }

# 5. 解码
Write-Host "[5/5] 解码日志..." -ForegroundColor Yellow
if (Test-Path $outDir) { Remove-Item -Recurse -Force $outDir }
python3 $script --decode bootlog.bin --out $outDir

# 结果
if (Test-Path $outDir) {
    $dirs = Get-ChildItem $outDir -Directory
    if ($dirs.Count -gt 0) {
        $logDir = Join-Path $outDir $dirs[0].Name
        Write-Host "`n=== 解码完成 ===" -ForegroundColor Green
        Write-Host "日志目录: $logDir" -ForegroundColor Green
        if (Test-Path "$logDir\header.txt") {
            Write-Host "`n--- header ---" -ForegroundColor Cyan
            Get-Content "$logDir\header.txt"
        }
        if (Test-Path "$logDir\msgbuf.txt") {
            $lines = (Get-Content "$logDir\msgbuf.txt").Count
            Write-Host "`nmsgbuf.txt: $lines 行" -ForegroundColor Cyan
            Write-Host "--- 最后 10 行 ---" -ForegroundColor Cyan
            Get-Content "$logDir\msgbuf.txt" -Tail 10
        }
    }
}

Write-Host "`n=== 完成 ===" -ForegroundColor Green
