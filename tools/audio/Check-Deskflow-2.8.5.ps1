# 只读验收。安装后立即执行，若超过半小时可用 -Since 指定开始安装前的本地时间。
param([datetime]$Since = (Get-Date).AddMinutes(-30))
$ErrorActionPreference = 'Stop'
if ($Since -ge (Get-Date)) { throw '检查起点必须早于当前时间' }
$issues = @()
# 仅轮询，不启动或重启服务，避免掩盖自动启动失败。
$limit = (Get-Date).AddSeconds(45)
do {
    $svc = Get-CimInstance Win32_Service -Filter "Name='Deskflow'"
    if (!$svc -or $svc.State -eq 'Running') { break }
    Start-Sleep -Seconds 2
} while ((Get-Date) -lt $limit)
if (!$svc -or $svc.State -ne 'Running') {
    $issues += "Deskflow 未运行或未安装 $($svc.State)"
} else {
    Write-Output "Deskflow RUNNING PID=$($svc.ProcessId)"
    # 锁定本次 MSI 文件指纹，防止旧版服务仍在运行时误报通过。
    $expected = @{
        'deskflow-daemon.exe' = '16878B9C9AA051C2E61840851E942A4CF8E7B2397B30BD4953D8114895DC75B3'
        'deskflow-core.exe' = '9ABD76A21FA3209F607BABC4693A3BDD0A545E8AFB2975B7EB2F39D48B03AA71'
        'vcruntime140.dll' = '184146852727A9DB4EEA06178716BEC3CDBB1015C911F6B0F915B184AD7775B2'
    }
    $dir = Split-Path ($svc.PathName -replace '(?i)\.exe.*$', '.exe').Trim('"')
    foreach ($name in $expected.Keys) {
        $path = Join-Path $dir $name
        if (!(Test-Path -LiteralPath $path)) { $issues += "缺少 $path"; continue }
        Write-Output "$path $((Get-Item -LiteralPath $path).VersionInfo.FileVersion)"
        if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -ne $expected[$name]) {
            $issues += "$name 与 2.8.5 安装包不一致"
        }
    }
    Start-Sleep -Seconds 10
    $after = Get-CimInstance Win32_Service -Filter "Name='Deskflow'"
    if ($after.State -ne 'Running' -or $after.ProcessId -ne $svc.ProcessId) {
        $issues += '服务在 10 秒内退出或重启'
    }
}
# 1920 可能以 11920 或事件正文出现。日志不可读时不能当作没有故障。
Write-Output "日志检查起点 $Since"
foreach ($query in @(
    @{LogName='System';ProviderName='Service Control Manager';Id=7009;StartTime=$Since},
    @{LogName='Application';ProviderName='MsiInstaller';StartTime=$Since}
)) {
    try {
        foreach ($event in (Get-WinEvent -FilterHashtable $query)) {
            $message = $event.Message + ' ' + $event.ToXml()
            if ($message -match 'Deskflow' -and ($event.Id -in 7009,1920,11920,11708 -or $event.Message -match '\b1920\b')) {
                $issues += "$($event.TimeCreated) $($event.ProviderName) $($event.Id) $($event.Message)"
            }
        }
    } catch {
        if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') { $issues += $_.Exception.Message }
    }
}
if ($issues.Count) { $issues | ForEach-Object { Write-Output "FAIL $_" }; exit 1 }
Write-Output 'PASS 2.8.5 文件一致，服务持续 RUNNING，检查时段内未发现相关错误。'
