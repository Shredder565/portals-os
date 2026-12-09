# Portals VM setup for VirtualBox on Windows.
#
# Downloads the newest Portals ISO, creates a VirtualBox VM named "Portals OS"
# with the right settings, and starts it. Run it again later to get a newer
# ISO into the same VM (your installed system is kept unless you choose -Fresh).
#
#   Double-click "Portals VM.bat"      (normal use)
#   portals-vm.ps1 -Fresh              (delete the VM and its disk, start over)
#
# WARNING: Portals is in early development and not meant to be used.
param(
    [switch]$Fresh,
    [string]$VmName = "Portals OS"
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"   # makes Invoke-WebRequest much faster
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo = "Shredder565/portals-os"
$Home_ = Join-Path $env:USERPROFILE "Portals"
New-Item -ItemType Directory -Force -Path $Home_ | Out-Null

function Say($msg) { Write-Host "`n== $msg" -ForegroundColor DarkYellow }
function Fail($msg) { Write-Host "`nERROR: $msg" -ForegroundColor Red; Read-Host "Press Enter to close"; exit 1 }

# --- VirtualBox -------------------------------------------------------------
$VBox = $null
foreach ($dir in @($env:VBOX_MSI_INSTALL_PATH, $env:VBOX_INSTALL_PATH,
                   "$env:ProgramFiles\Oracle\VirtualBox")) {
    if ($dir -and (Test-Path (Join-Path $dir "VBoxManage.exe"))) {
        $VBox = Join-Path $dir "VBoxManage.exe"; break
    }
}
if (-not $VBox) { Fail "VirtualBox was not found. Install it from https://www.virtualbox.org and run this again." }

function VBox {
    & $VBox @args
    if ($LASTEXITCODE -ne 0) { Fail "VBoxManage $($args -join ' ') failed" }
}

$vmExists = (& $VBox list vms) -match "^`"$([regex]::Escape($VmName))`" "
$running  = (& $VBox list runningvms) -match "^`"$([regex]::Escape($VmName))`" "
if ($running) { Fail "The $VmName VM is running. Shut it down first (inside Portals: Start > Leave > Shut Down)." }

# --- Newest ISO -------------------------------------------------------------
Say "Looking for the newest Portals ISO"
$releases = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases?per_page=30" `
    -Headers @{ "User-Agent" = "portals-vm" }
$iso = $releases | Where-Object { $_.tag_name -match '^iso-\d+$' } |
    Sort-Object { [int]($_.tag_name -replace 'iso-', '') } -Descending | Select-Object -First 1
if (-not $iso) { Fail "No Portals ISO release found." }
$asset = $iso.assets | Where-Object { $_.name -like "*.iso" } | Select-Object -First 1
$isoPath = Join-Path $Home_ "portals-$($iso.tag_name).iso"
Write-Host "Newest: $($iso.tag_name) ($([math]::Round($asset.size / 1GB, 2)) GB)"

if (-not (Test-Path $isoPath)) {
    Say "Downloading $($iso.tag_name) (this takes a few minutes)"
    $tmp = "$isoPath.part"
    try {
        Start-BitsTransfer -Source $asset.browser_download_url -Destination $tmp -DisplayName "Portals $($iso.tag_name)"
    } catch {
        Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $tmp -UseBasicParsing
    }
    if ($asset.digest -like "sha256:*") {
        $want = $asset.digest.Substring(7)
        $got = (Get-FileHash -Algorithm SHA256 $tmp).Hash.ToLower()
        if ($got -ne $want) { Remove-Item $tmp; Fail "The download is damaged (checksum mismatch). Run this again." }
    }
    Move-Item -Force $tmp $isoPath
    # Keep only this ISO and the one before it.
    Get-ChildItem $Home_ -Filter "portals-iso-*.iso" | Sort-Object LastWriteTime -Descending |
        Select-Object -Skip 2 | Remove-Item -ErrorAction SilentlyContinue
} else {
    Write-Host "Already downloaded: $isoPath"
}

# --- VM ---------------------------------------------------------------------
if ($vmExists -and $Fresh) {
    Say "Deleting the old $VmName VM and its disk"
    VBox unregistervm $VmName --delete
    $vmExists = $false
}

$newVm = -not $vmExists
if ($newVm) {
    Say "One question before the install"
    $defaultName = (Get-CimInstance Win32_UserAccount -Filter "Name='$env:USERNAME' AND LocalAccount=True" -ErrorAction SilentlyContinue).FullName
    if (-not $defaultName) { $defaultName = $env:USERNAME }
    $fullName = Read-Host "Your name for Portals [$defaultName]"
    if (-not $fullName) { $fullName = $defaultName }
    $sec = Read-Host "Password for Portals (leave empty for none - test machines only)" -AsSecureString
    $password = [Runtime.InteropServices.Marshal]::PtrToStringAuto(
        [Runtime.InteropServices.Marshal]::SecureStringToBSTR($sec))

    Say "Creating the $VmName VM"
    $ramMB = [math]::Min(8192, [math]::Max(4096,
        [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1MB / 4)))
    $cpus = [math]::Min(4, [math]::Max(2, [int]([Environment]::ProcessorCount / 2)))

    VBox createvm --name $VmName --ostype Debian_64 --register
    VBox modifyvm $VmName --memory $ramMB --cpus $cpus --firmware efi `
        --graphicscontroller vmsvga --vram 256 --accelerate-3d on --mouse usbtablet `
        --nic1 nat --clipboard-mode bidirectional --drag-and-drop bidirectional `
        --boot1 disk --boot2 dvd --boot3 none --boot4 none

    $vmDir = Split-Path -Parent ((& $VBox showvminfo $VmName --machinereadable |
        Select-String '^CfgFile=').ToString().Split('=', 2)[1].Trim('"'))
    $disk = Join-Path $vmDir "$VmName.vdi"
    VBox createmedium disk --filename $disk --size 40960 --format VDI
    VBox storagectl $VmName --name SATA --add sata --controller IntelAhci --portcount 2
    VBox storageattach $VmName --storagectl SATA --port 0 --device 0 --type hdd --medium $disk
    Write-Host "VM created: $ramMB MB memory, $cpus processors, 40 GB disk"
}

Say "Attaching $($iso.tag_name)"
VBox storageattach $VmName --storagectl SATA --port 1 --device 0 --type dvddrive --medium $isoPath

if (-not $newVm) {
    # Graphics acceleration makes the desktop and Firefox much faster (older VMs lacked it).
    & $VBox modifyvm $VmName --vram 256 --accelerate-3d on 2>$null | Out-Null
    Say "Starting $VmName"
    VBox startvm $VmName --type gui
    Write-Host @"

Your installed Portals is starting. To start over with a clean VM and a fresh
automatic install, run:  powershell -ExecutionPolicy Bypass -File portals-vm.ps1 -Fresh
"@
    Read-Host "Press Enter to close"
    exit 0
}

# --- Automatic install -------------------------------------------------------
# Windows time zone -> the name Linux uses (PowerShell 7 can convert; Windows
# PowerShell 5 uses this table, falling back to UTC).
$tzMap = @{
    "Eastern Standard Time" = "America/New_York"; "Central Standard Time" = "America/Chicago"
    "Mountain Standard Time" = "America/Denver"; "US Mountain Standard Time" = "America/Phoenix"
    "Pacific Standard Time" = "America/Los_Angeles"; "Alaskan Standard Time" = "America/Anchorage"
    "Hawaiian Standard Time" = "Pacific/Honolulu"; "Atlantic Standard Time" = "America/Halifax"
    "Newfoundland Standard Time" = "America/St_Johns"; "GMT Standard Time" = "Europe/London"
    "W. Europe Standard Time" = "Europe/Berlin"; "Romance Standard Time" = "Europe/Paris"
    "Central Europe Standard Time" = "Europe/Budapest"; "Central European Standard Time" = "Europe/Warsaw"
    "E. Europe Standard Time" = "Europe/Bucharest"; "FLE Standard Time" = "Europe/Kiev"
    "AUS Eastern Standard Time" = "Australia/Sydney"; "Tokyo Standard Time" = "Asia/Tokyo"
    "India Standard Time" = "Asia/Kolkata"; "China Standard Time" = "Asia/Shanghai"
    "UTC" = "Etc/UTC"
}
$winTz = (Get-TimeZone).Id
$tz = $null
try { $iana = $null; if ([TimeZoneInfo]::TryConvertWindowsIdToIanaId($winTz, [ref]$iana)) { $tz = $iana } } catch { }
if (-not $tz) { $tz = $tzMap[$winTz] }
if (-not $tz) { $tz = "Etc/UTC" }

Say "Starting the automatic install ($tz)"
VBox guestproperty set $VmName /Portals/AutoInstall 1
VBox guestproperty set $VmName /Portals/FullName $fullName
VBox guestproperty set $VmName /Portals/Timezone $tz
VBox guestproperty set $VmName /Portals/Keyboard us
VBox guestproperty set $VmName /Portals/Status waiting
if ($password) { VBox guestproperty set $VmName /Portals/Password $password }
VBox startvm $VmName --type gui

Write-Host "Portals is starting and will install itself. This takes about 10-20 minutes."
Write-Host "You don't need to click anything in the VM window."
$deadline = (Get-Date).AddMinutes(60)
$last = ""
$started = Get-Date
while ($true) {
    Start-Sleep -Seconds 5
    $status = ((& $VBox guestproperty get $VmName /Portals/Status) -replace '^Value:\s*', '').Trim()
    if ($status -and $status -ne $last -and $status -ne "No value set!") {
        Write-Host ("  [{0:mm\:ss}] {1}" -f ((Get-Date) - $started), $status); $last = $status
    }
    $state = ((& $VBox showvminfo $VmName --machinereadable | Select-String '^VMState=').ToString().Split('=', 2)[1].Trim('"'))
    if ($state -eq "poweroff" -or $state -eq "aborted") { break }
    if ((Get-Date) -gt $deadline) { break }
    if ($status -like "waiting*" -and ((Get-Date) - $started).TotalMinutes -gt 6) {
        Write-Host "  The VM has not started installing after 6 minutes." -ForegroundColor Red
        Write-Host "  This ISO may be older than the one-click installer, or the VirtualBox guest tools did not start."
        Write-Host "  You can install by hand in the VM: Start menu > Install Portals."
        break
    }
}

# The password is not kept in the VM's settings.
& $VBox guestproperty delete $VmName /Portals/Password | Out-Null
& $VBox guestproperty delete $VmName /Portals/AutoInstall | Out-Null

if ($status -eq "done") {
    Say "Installed. Restarting $VmName from its disk"
    Start-Sleep -Seconds 3
    VBox storageattach $VmName --storagectl SATA --port 1 --device 0 --type dvddrive --medium emptydrive
    VBox startvm $VmName --type gui
    Write-Host "`nPortals is installed and starting. You'll be signed in automatically."
} elseif ($status -like "failed*") {
    Write-Host "`nThe install stopped: $status" -ForegroundColor Red
    Write-Host "The details are in the VM at /var/log/portals-install.log. Send a screenshot of this window."
}
Read-Host "Press Enter to close"
