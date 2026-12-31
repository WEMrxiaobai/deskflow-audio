# 只读分析 Deskflow DEBUG 日志。可同时传入主机和客户端的日志文件，按阶段分别汇总。
# 用法：.\Measure-DeskflowMouse.ps1 .\server.log .\client.log
param([Parameter(Mandatory=$true, Position=0, ValueFromRemainingArguments=$true)][string[]]$LogPath)
$ErrorActionPreference = 'Stop'
$labels = [ordered]@{captured='主机采集';sent='网络发送';received='网络接收';forwarded='客户端转发';injected='系统注入'}
$pattern = 'mouse rate (captured|sent|received|forwarded|injected) ([0-9]+[.,][0-9]+) Hz, failed=(\d+)'
foreach ($path in $LogPath) {
    $entries = @(Select-String -LiteralPath $path -Pattern $pattern | ForEach-Object {
        $fields = $_.Matches[0].Groups
        [pscustomobject]@{
            Stage = $fields[1].Value
            Hz = [double]::Parse($fields[2].Value.Replace(',','.'), [Globalization.CultureInfo]::InvariantCulture)
            Failures = [int]$fields[3].Value
        }
    })
    if (!$entries.Count) {
        Write-Warning "$path 未找到采样，请将日志级别设为 DEBUG，连续跨屏移动鼠标至少 10 秒后重试。"
        continue
    }
    foreach ($stage in $labels.Keys) {
        $rows = @($entries | Where-Object { $_.Stage -eq $stage })
        if (!$rows.Count) { continue }
        $stats = $rows | Measure-Object -Property Hz -Average -Minimum -Maximum
        [pscustomobject]@{
            日志 = Split-Path -Leaf $path
            阶段 = $labels[$stage]
            样本数 = $rows.Count
            平均Hz = [math]::Round($stats.Average,1)
            最低Hz = $stats.Minimum
            最高Hz = $stats.Maximum
            失败次数 = ($rows | Measure-Object -Property Failures -Sum).Sum
        }
    }
}
