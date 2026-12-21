$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

function Get-DnsCacheName([string]$Name) {
    $name = $Name.Trim().TrimEnd('.').ToLowerInvariant()
    if ($name.Length -le 253 -and $name -match '^(?:[a-z0-9_][a-z0-9_-]{0,62}\.)*[a-z0-9_][a-z0-9_-]{0,62}$') {
        return $name
    }
}

function Test-DnsCacheZone([string]$Name, [string[]]$Zones) {
    foreach ($zone in $Zones) {
        if ($Name -eq $zone -or $Name.EndsWith('.' + $zone, [StringComparison]::Ordinal)) { return $true }
    }
    return $false
}

function Write-DnsCacheFile([string]$Path, [byte[]]$Bytes) {
    $temp = $Path + '.' + [guid]::NewGuid().ToString('N')
    $backup = $temp + '.bak'
    try {
        [IO.File]::WriteAllBytes($temp, $Bytes)
        if ([IO.File]::Exists($Path)) {
            # ReplaceFile preserves the original ACL. Keep a backup for the
            # Windows error cases in which the original has already moved.
            [IO.File]::Replace($temp, $Path, $backup)
            [IO.File]::Delete($backup)
        } else {
            [IO.File]::Move($temp, $Path)
        }
    } catch {
        if (![IO.File]::Exists($Path) -and [IO.File]::Exists($backup)) {
            [IO.File]::Move($backup, $Path)
        }
        throw
    } finally {
        if ([IO.File]::Exists($temp)) { [IO.File]::Delete($temp) }
    }
}

function Test-DnsCacheOwner([int]$ProcessId, [long]$Started) {
    $process = Get-Process -Id $ProcessId -ErrorAction SilentlyContinue
    if (!$process) { return $false }
    try { return $process.StartTime.ToFileTimeUtc() -eq $Started }
    catch { return $true }
}

function Get-DnsCacheHostsText([string]$Text, [string]$Owner, $Overrides) {
    $retained = [Text.StringBuilder]::new()
    $occupied = @{}
    $liveOwners = @{}
    # Keep every unowned line byte for byte, including its line terminator.
    foreach ($line in [regex]::Matches($Text, '[^\r\n]*(?:\r\n|\n|\r|$)')) {
        if (!$line.Length) { continue }
        if ($line.Value -match '^\S+[ \t]+\S+[ \t]+# OcelotDnsCache (\d+)-(\d+)(?:\r\n|\n|\r)?$') {
            $processId = 0
            $started = [long]0
            if ([int]::TryParse($Matches[1], [ref]$processId) -and [long]::TryParse($Matches[2], [ref]$started)) {
                $marker = "$processId-$started"
                if (!$liveOwners.ContainsKey($marker)) {
                    $liveOwners[$marker] = $marker -ne $Owner -and (Test-DnsCacheOwner $processId $started)
                }
                if (!$liveOwners[$marker]) { continue }
            }
        }
        $null = $retained.Append($line.Value)
        $content = ($line.Value -split '#', 2)[0].Trim().TrimStart([char]0xef, [char]0xbb, [char]0xbf)
        $fields = @($content -split '[ \t]+')
        $address = $null
        if ($fields.Count -lt 2 -or ![Net.IPAddress]::TryParse($fields[0], [ref]$address)) { continue }
        foreach ($field in $fields[1..($fields.Count - 1)]) { $occupied[$field.TrimEnd('.')] = $true }
    }
    foreach ($record in $Overrides) {
        if ($occupied.ContainsKey($record.Name)) { continue }
        if ($retained.Length -and $retained[$retained.Length - 1] -notin @([char]13, [char]10)) {
            $null = $retained.Append("`r`n")
        }
        $null = $retained.Append("$($record.Address)`t$($record.Name)`t# OcelotDnsCache $Owner`r`n")
    }
    return $retained.ToString()
}

function Set-DnsCacheHosts([string]$Path, [string]$Owner, $Overrides) {
    $mutex = [Threading.Mutex]::new($false, 'Global\OcelotDnsCacheHosts')
    $locked = $false
    try {
        try { $locked = $mutex.WaitOne(1500) }
        catch [Threading.AbandonedMutexException] { $locked = $true }
        if (!$locked) { throw 'The hosts file is in use by another Ocelot process.' }
        if (![IO.File]::Exists($Path)) {
            if ($Overrides.Count) { throw 'The Windows hosts file is missing.' }
            return 0
        }
        # Latin-1 is used as a byte-preserving view of the existing file.
        $encoding = [Text.Encoding]::GetEncoding(28591)
        $original = $encoding.GetString([IO.File]::ReadAllBytes($Path))
        if ($original.Contains([string][char]0)) { throw 'The Windows hosts file has an unsupported encoding.' }
        $replacement = Get-DnsCacheHostsText $original $Owner $Overrides
        if ($replacement -cne $original) {
            if ($encoding.GetString([IO.File]::ReadAllBytes($Path)) -cne $original) {
                throw 'The Windows hosts file changed during the update.'
            }
            Write-DnsCacheFile $Path ($encoding.GetBytes($replacement))
            Clear-DnsClientCache
        }
        $pattern = '(?m)^\S+\t([^\s]+)\t# OcelotDnsCache ' + [regex]::Escape($Owner) + '\r?$'
        return @([regex]::Matches($replacement, $pattern) | ForEach-Object { $_.Groups[1].Value } |
            Select-Object -Unique).Count
    } finally {
        if ($locked) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

function Resolve-DnsCacheRecord([string]$Name, [string]$Type, [string[]]$Servers, [long]$Now) {
    $offline = $true
    $denied = $false
    foreach ($server in $Servers) {
        try {
            $answers = @(Resolve-DnsName -Name ($Name + '.') -Type $Type -Server $server `
                -DnsOnly -NoHostsFile -QuickTimeout -ErrorAction Stop |
                Where-Object { $_.Section -eq 'Answer' })
            $ttl = 86400
            $addresses = @()
            foreach ($answer in $answers) {
                if ($answer.Type -in @($Type, 'CNAME')) { $ttl = [Math]::Min($ttl, [int]$answer.TTL) }
                if ($answer.Type -eq $Type) {
                    $address = $null
                    if ([Net.IPAddress]::TryParse([string]$answer.IPAddress, [ref]$address)) {
                        $addresses += $address.ToString()
                    }
                }
            }
            return @{ Status='Answered'; Addresses=@($addresses | Select-Object -Unique -First 8); Until=$Now + $ttl }
        } catch {
            if ($_.FullyQualifiedErrorId -match '^DNS_ERROR_RCODE_NAME_ERROR(,|$)') {
                return @{ Status='Missing' }
            }
            if ($_.FullyQualifiedErrorId -match '^DNS_INFO_NO_RECORDS(,|$)') {
                return @{ Status='Answered'; Addresses=@(); Until=$Now }
            }
            if ($_.FullyQualifiedErrorId -match '^DNS_ERROR_RCODE_REFUSED(,|$)') { $denied = $true }
            if ($_.FullyQualifiedErrorId -notmatch '^(ERROR_TIMEOUT|WSAETIMEDOUT|WSAENOTCONN|10057|WSAENETUNREACH|10051|DNS_ERROR_NO_DNS_SERVERS)(,|$)') {
                $offline = $false
            }
        }
    }
    if ($denied) { return @{ Status='Answered'; Addresses=@(); Until=$Now } }
    return @{ Status='Unavailable'; Offline=$offline }
}

function Update-DnsFallback($Request, [string]$Owner, [string]$HostsPath) {
    $zones = @($Request.Zones | ForEach-Object { Get-DnsCacheName (([string]$_).TrimStart('.')) } | Sort-Object -Unique)
    if (!$zones.Count) { throw 'The VPN has no explicit DNS zones.' }
    $servers = @($Request.Servers | ForEach-Object {
        $address = $null
        if ([Net.IPAddress]::TryParse([string]$_, [ref]$address)) { $address.ToString() }
    } | Select-Object -Unique)
    $scope = ($zones -join ',') + '|' + (($servers | Sort-Object) -join ',')
    $now = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
    $records = @{}
    if ([IO.File]::Exists($Request.CachePath)) {
        $cache = [IO.File]::ReadAllText($Request.CachePath) | ConvertFrom-Json
        if ($cache.Scope -eq $scope) {
            foreach ($record in $cache.Records) {
                $name = Get-DnsCacheName $record.Name
                if (!$name -or !(Test-DnsCacheZone $name $zones) -or $record.Type -notin @('A','AAAA') -or
                    $record.Checked -gt $now -or $record.Checked -le $now - 86400) { continue }
                $addresses = @(foreach ($ip in $record.Addresses) {
                    $address = $null
                    if ([Net.IPAddress]::TryParse([string]$ip, [ref]$address) -and
                        (($record.Type -eq 'A') -eq ($address.AddressFamily -eq [Net.Sockets.AddressFamily]::InterNetwork))) {
                        $address.ToString()
                    }
                })
                if ($addresses.Count) { $record.Addresses = $addresses; $records[($name + '|' + $record.Type)] = $record }
            }
        }
    }
    # Manual entries are stored separately and never learned as DNS answers.
    $manual = @{}
    if ($Request.PSObject.Properties['Manual']) {
        foreach ($entry in $Request.Manual) {
            $name = Get-DnsCacheName $entry.Name
            $ip = $null
            if ($name -and (Test-DnsCacheZone $name $zones) -and
                [Net.IPAddress]::TryParse([string]$entry.Address, [ref]$ip) -and
                $ip.AddressFamily -eq [Net.Sockets.AddressFamily]::InterNetwork -and
                $ip.ToString() -ceq $entry.Address) {
                $manual[$name] = [pscustomobject]@{ Name=$name; Address=$ip.ToString() }
            }
        }
    }
    if (!$servers.Count) {
        $ownerParts = $Owner -split '-'
        if (!(Test-DnsCacheOwner ([int]$ownerParts[0]) ([long]$ownerParts[1]))) { return }
        $count = Set-DnsCacheHosts $HostsPath $Owner @($manual.Values | Sort-Object Name)
        return @{ Attempts=@{}; Names=0; Fallback=$count; Failures=0 }
    }
    $seen = @{}
    foreach ($candidate in @(Get-DnsClientCache)) {
        if ($candidate.Status -ne 0 -or $candidate.Type -notin @(1, 5, 28)) { continue }
        foreach ($candidateName in @($candidate.Entry, $candidate.Name)) {
            $name = Get-DnsCacheName $candidateName
            if ($name -and (Test-DnsCacheZone $name $zones)) { $seen[$name] = $true }
        }
    }
    foreach ($record in $records.Values) { $seen[$record.Name] = $true }
    $targets = @(foreach ($name in $seen.Keys) {
        if ($manual.ContainsKey($name)) { continue }
        foreach ($type in @('A', 'AAAA')) {
            $key = $name + '|' + $type
            $record = $records[$key]
            $last = if ($Request.Attempts.PSObject.Properties[$key]) { [long]$Request.Attempts.$key } else { 0 }
            $due = $Request.Force -or ($record -and ($record.Fallback -or $record.Until -le $now)) -or
                (!$record -and $last -le $now - 120)
            [pscustomobject]@{ Key=$key; Name=$name; Type=$type; Last=$last; Due=$due }
        }
    })
    $attempts = @{}
    $failures = 0
    $offlineResponses = 0
    $answers = 0
    $ordered = @($targets | Sort-Object Last, Name, Type)
    $selected = @($ordered | Where-Object Due | Select-Object -First 16)
    if ($selected.Count -lt 2) {
        # Probe even while the DNS TTL is fresh: a second VPN can start
        # interfering before the Windows DNS cache expires.
        $selected += @($ordered | Where-Object { !$_.Due } | Select-Object -First (2 - $selected.Count))
    }
    $missing = @{}
    foreach ($target in $selected) {
        if ($missing.ContainsKey($target.Name)) { continue }
        $attempts[$target.Key] = $now
        $result = Resolve-DnsCacheRecord $target.Name $target.Type $servers $now
        if ($result.Status -eq 'Unavailable') {
            $failures++
            if ($result.Offline) { $offlineResponses++ }
            if ($records.ContainsKey($target.Key)) { $records[$target.Key].Fallback = $true }
            # Two failed lookups with no DNS response indicate a resolver outage.
            if ($offlineResponses -ge 2 -and !$answers) {
                foreach ($record in $records.Values) { $record.Fallback = $true }
                break
            }
            continue
        }
        $answers++
        if ($result.Status -eq 'Missing') {
            $missing[$target.Name] = $true
            $records.Remove($target.Name + '|A')
            $records.Remove($target.Name + '|AAAA')
            continue
        }
        if (!$result.Addresses.Count) { $records.Remove($target.Key); continue }
        $records[$target.Key] = [pscustomobject]@{
            Name=$target.Name; Type=$target.Type; Addresses=$result.Addresses
            Checked=$now; Until=[long]$result.Until; Fallback=$false
        }
    }
    $saved = @($records.Values | Sort-Object Checked -Descending | Select-Object -First 256)
    $json = @{ Scope=$scope; Records=$saved } | ConvertTo-Json -Depth 6 -Compress
    $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Request.CachePath))
    Write-DnsCacheFile $Request.CachePath ([Text.Encoding]::UTF8.GetBytes($json))
    $overrides = @($manual.Values) + @(foreach ($record in $saved) {
        if ($record.Fallback -and !$manual.ContainsKey($record.Name)) {
            foreach ($ip in $record.Addresses) { [pscustomobject]@{ Name=$record.Name; Address=$ip } }
        }
    })
    $ownerParts = $Owner -split '-'
    if (!(Test-DnsCacheOwner ([int]$ownerParts[0]) ([long]$ownerParts[1]))) { return }
    $applied = Set-DnsCacheHosts $HostsPath $Owner @($overrides | Sort-Object Name, Address)
    return @{ Attempts=$attempts
        Names=@($saved | ForEach-Object Name | Select-Object -Unique).Count
        Fallback=$applied
        Failures=$failures }
}

if ($MyInvocation.InvocationName -ne '.') {
    try {
        [Console]::InputEncoding = [Text.Encoding]::UTF8
        [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
        $request = [Console]::In.ReadToEnd() | ConvertFrom-Json
        $process = Get-Process -Id ([int]$request.ProcessId)
        $owner = "$($process.Id)-$($process.StartTime.ToFileTimeUtc())"
        $hostsPath = Join-Path $env:SystemRoot 'System32\drivers\etc\hosts'
        switch ($request.Action) {
            'Refresh' { Update-DnsFallback $request $owner $hostsPath | ConvertTo-Json -Depth 6 -Compress }
            'Clear' {
                $null = Set-DnsCacheHosts $hostsPath $owner @()
                if ([IO.File]::Exists($request.CachePath)) { [IO.File]::Delete($request.CachePath) }
            }
            'ClearInactive' {
                if ([IO.File]::Exists($request.CachePath)) { [IO.File]::Delete($request.CachePath) }
            }
            'Cleanup' { $null = Set-DnsCacheHosts $hostsPath $owner @() }
            default { throw 'Unknown DNS cache operation.' }
        }
    } catch {
        [Console]::Error.WriteLine($_.Exception.Message)
        exit 1
    }
}
