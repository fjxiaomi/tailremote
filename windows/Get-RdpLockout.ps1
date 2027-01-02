# 仅在被连接的 Windows 主机上读取安全日志，不发起登录、不修改账户或审核策略。
# At 是主机本地时间。若提升权限时使用其他账户，请用 Account 指定发生锁定的本地用户名。
[CmdletBinding()]
param(
    [datetime]$At = (Get-Date),
    [ValidateNotNullOrEmpty()][string]$Account = $env:USERNAME
)

$filter = @{
    LogName = 'Security'
    ProviderName = 'Microsoft-Windows-Security-Auditing'
    Id = 4625, 4740, 4767, 4776
    StartTime = $At.AddMinutes(-30)
    EndTime = $At.AddMinutes(15)
}

# 同一次失败可能同时产生 4625 和 4776，不能将两种事件相加作为输错密码的次数。
function Get-LockoutRow($Event) {
    $f = @{}
    foreach ($field in ([xml]$Event.ToXml()).Event.EventData.Data) {
        $f[$field.Name] = $field.InnerText
    }
    if ($f.TargetUserName -ne $Account) { return }
    $status = $f.Status
    if ($f.SubStatus -and $f.SubStatus -notmatch '^0x0+$') { $status = $f.SubStatus }
    $source = $f.WorkstationName
    if ($Event.Id -eq 4776) { $source = $f.Workstation }
    # 4740 事件模板的 TargetDomainName 对应调用方计算机，不能套用到 4625。
    if ($Event.Id -eq 4740) {
        $source = $f.CallerComputerName
        if (-not $source) { $source = $f.TargetDomainName }
    }
    $reason = switch ($Event.Id) {
        4740 { '触发锁定' }
        4767 { '解锁记录' }
        default {
            switch ($status) {
                '0xc000006a' { '密码错误' }
                '0xc0000234' { '已经锁定' }
                '0xc000006d' { '认证失败' }
                '0x0'        { '凭据有效' }
                default      { '见状态码' }
            }
        }
    }
    # 不输出完整事件、账号、进程路径或登录凭据，只保留判断来源需要的字段。
    [pscustomobject]@{
        时间 = $Event.TimeCreated.ToString('MM-dd HH:mm:ss')
        事件 = $Event.Id
        结果 = $reason
        状态码 = $status
        登录类型 = $f.LogonType
        来源IP = $f.IpAddress
        来源主机 = $source
        进程 = ($f.ProcessName -split '\\')[-1]
    }
}

try {
    # 先验证读取权限，避免把拒绝访问误报为没有失败记录。
    $null = Get-WinEvent -ListLog Security -ErrorAction Stop
    $rows = @(Get-WinEvent -FilterHashtable $filter -Oldest -ErrorAction Stop |
        ForEach-Object { Get-LockoutRow $_ })
} catch {
    if ($_.FullyQualifiedErrorId -notlike 'NoMatchingEventsFound*') {
        Write-Error "安全日志读取失败。请在被连接的电脑上以管理员身份打开 PowerShell 后再运行。$($_.Exception.Message)"
        return
    }
    $rows = @()
}
if (-not $rows.Count) {
    Write-Warning '该时段未查到此账户的相关记录。请核对用户名、时间及审核日志是否保留。'
    return
}
$rows | Format-Table -AutoSize -Wrap
if ($rows.事件 -notcontains 4740) {
    Write-Warning '未查到触发锁定的 4740 事件，不能仅凭“已经锁定”判断起因。'
}
