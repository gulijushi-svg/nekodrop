# Fetches what the build needs into third_party\ (not in this repository):
#   winawdl         radio pipe, RTL8852CE radio, awdld (OWL), Wintun, AirDrop engine (MIT/GPL-2.0/GPL-3.0)
#   devourer        winawdl's Realtek RTL8852CE user-mode radio library (GPL-2.0)
#   ForbiddenItlwm  iwlwifi firmware and its licence (GPL-2.0 / Intel redistribution)
#   linux-firmware  the MediaTek MT7902/MT7921/MT7922, Realtek RTL8922AE and Intel BE200/BE201 firmware and their licences
#   anDrop          its Huawei Share runtime for the optional Huawei Share worker (GPL-3.0)
#   WirDrop         its Apple ID sign-in (appleid.exe, appleid-anisette.exe) for Contacts Only (MIT)
#   winlibs MinGW   GCC for awdld
#   WDK (NuGet)     UMDF headers and tools, only when no WDK is installed
# Pinned to the versions nekodrop is tested with; the downloads are checked by SHA-256.
# -Rtw89Only fetches just the RTL8922AE firmware, -RtlRadioOnly just winawdl and devourer
# (what the Realtek radio nekodrop-radio-rtl.exe and scripts\patch-radio-rtl.py need).
param([switch]$Rtw89Only, [switch]$RtlRadioOnly)

$ErrorActionPreference = 'Stop'
$tp = Join-Path (Split-Path $PSScriptRoot -Parent) 'third_party'
New-Item -ItemType Directory -Force $tp | Out-Null

function Get-Repo($name, $url, $commit) {
  $dir = Join-Path $tp $name
  if (-not (Test-Path "$dir\.git")) { git clone --quiet $url $dir; if ($LASTEXITCODE) { throw "clone $url failed" } }
  git -C $dir fetch --quiet origin
  git -C $dir checkout --quiet $commit
  if ($LASTEXITCODE) { throw "$name`: commit $commit not found" }
  "$name @ $($commit.Substring(0, 7))"
}

function Get-File($url, $out, $sha256) {
  if (-not (Test-Path $out)) { Invoke-WebRequest $url -OutFile $out -UseBasicParsing }
  $got = (Get-FileHash $out -Algorithm SHA256).Hash
  if ($sha256 -and $got -ne $sha256) { Remove-Item $out; throw "$out`: SHA-256 $got, expected $sha256" }
}

$lfw = 'a1ebb5ad7eae3caca60b8b3db5792cf43339ba58'
$rtw89Firmware = @(
  @('rtw89/rtw8922a_fw.bin', '84458F2FA7C9A730FAE242D858A82814141421D66A1F672A10121982513DAF6D'),
  @('rtw89/rtw8922a_fw-1.bin', '4340BC322912F30F1793BB57A1747C23B15E40DB2DF628D6687D1DDF722F2828'),
  @('rtw89/rtw8922a_fw-2.bin', '9CA08CD3098B954CC0D44EDD5C0B079877E5DD9B98D55CFEC1C302B41475D88C'),
  @('rtw89/rtw8922a_fw-3.bin', '484F496BC149706B92C7352925FEF4155FECB60BC61EC0F5C55A3B651ED915F4'),
  @('rtw89/rtw8922a_fw-4.bin', 'D11927F593C82879BD0437435475D7915A60932374747984B3DC906A23009DEA'),
  @('LICENSES/LICENCE.rtlwifi_firmware.txt', 'A61351665B4F264F6C631364F85B907D8F8F41F8B369533EF4021765F9F3B62E')
)
function Get-Rtw89Firmware {
  $rtw89Fw = Join-Path $tp 'linux-firmware-rtw8922a'
  New-Item -ItemType Directory -Force $rtw89Fw | Out-Null
  foreach ($f in $rtw89Firmware) {
    Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/$($f[0])" `
             (Join-Path $rtw89Fw (Split-Path $f[0] -Leaf)) $f[1]
  }
  "linux-firmware (Realtek RTL8922AE) @ $($lfw.Substring(0, 7))"
}

if ($Rtw89Only) {
  Get-Rtw89Firmware
  return
}

if ($RtlRadioOnly) {
  # The Realtek radio (rtlradio/ -> nekodrop-radio-rtl.exe): winawdl's radio sources and
  # devourer, the HAL it links. scripts\patch-radio-rtl.py patches both (peer channel, low
  # DMA pages, and the RTL8852BE BT-Coex fixes) before anything is built.
  Get-Repo winawdl https://github.com/raph559/winawdl.git 0db7031589dc2bca03c0893db341176376962047
  Get-Repo 'winawdl\upstream\devourer' https://github.com/xiaoyueRX/devourer.git 5392cec53545c352c12bdf42880c4941c844d592
  return
}

Get-Repo winawdl https://github.com/raph559/winawdl.git 0db7031589dc2bca03c0893db341176376962047
Get-Repo 'winawdl\upstream\devourer' https://github.com/xiaoyueRX/devourer.git 5392cec53545c352c12bdf42880c4941c844d592
Get-Repo ForbiddenItlwm https://github.com/retropineaple/ForbiddenItlwm.git 96ff71e0211789239f6fbf6b64ac8e7fd22b41aa
Get-Repo WirDrop https://github.com/JungyoKim/WirDrop.git 7c5308ca7fb9ee3d375e4c4ca93f7f9d6a7542a6
Get-Repo quickshare-cli https://github.com/adityatelange/quickshare-cli-py.git 891c73b88720587470cec602bfe5a9cc321ef25a
Get-Repo androp https://github.com/TakeruF/androp.git e16323d9adfc14af0683b5e8f602a14760516e45

# Bz-hr firmware for the AX203 on Arrow Lake (8086:7740), which ForbiddenItlwm
# does not carry: iwlwifi-bz-b0-hr-b0-100 (core 97, the newest for this RF; the
# file's "100" is the packaging version) from linux-firmware (Intel licence).
$fwDir = Join-Path $tp 'firmware'
New-Item -ItemType Directory -Force $fwDir | Out-Null
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-bz-b0-hr-b0-100.ucode" `
         "$fwDir\iwlwifi-bz-b0-hr-b0-100.ucode" '589ACC51DD2753BE24C0355AF8074A72A43DBABCBF2A34D709F7D8AAE4FFC2ED'
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-bz-b0-hr-b0.pnvm" `
         "$fwDir\iwlwifi-bz-b0-hr-b0.pnvm" '9C6BFCD07D6E15711EB8E5E7ABA83018999C2D65079FE38997641001C0A46EEB'
'iwlwifi-bz-b0-hr-b0-100.ucode + pnvm (Bz-hr, AX203)'
# Bz-gf: the AX211 on Arrow Lake (8086:7740 with the GF radio, #30), same core 97.
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-bz-b0-gf-a0-100.ucode" `
         "$fwDir\iwlwifi-bz-b0-gf-a0-100.ucode" 'FAC2D6609A1983CBDE715BF030F13116AC7D50252C22EDC62FFD260BC655CA3E'
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-bz-b0-gf-a0.pnvm" `
         "$fwDir\iwlwifi-bz-b0-gf-a0.pnvm" 'F9D1DB89359AF5426D4B912EDDBCCC29260C98991EA2B5BE07154519198F3572'
'iwlwifi-bz-b0-gf-a0-100.ucode + pnvm (Bz-gf, AX211 on Arrow Lake)'
# Ma-gf: the AX211 on Meteor Lake (8086:7E40), API 89 with the MLD command set.
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-ma-b0-gf-a0-89.ucode" `
         "$fwDir\iwlwifi-ma-b0-gf-a0-89.ucode" 'FD745741F4B9D722CFDC313747F04B4375C1E30370B97DE59E2E9712E151822E'
Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/intel/iwlwifi/iwlwifi-ma-b0-gf-a0.pnvm" `
         "$fwDir\iwlwifi-ma-b0-gf-a0.pnvm" '9D540DDE17B8FCE6BC08D39AC7745BAFA724B6D49825C745AEB5650223424D98'
'iwlwifi-ma-b0-gf-a0-89.ucode + pnvm (Ma-gf, AX211 on Meteor Lake)'

# MT7902 firmware: three files, not a clone of all of linux-firmware. From its
# GitLab copy: git.kernel.org answers scripts with a bot check page.
$mtFw = Join-Path $tp 'linux-firmware-mt7902'
New-Item -ItemType Directory -Force $mtFw | Out-Null
foreach ($f in @(@('mediatek/WIFI_RAM_CODE_MT7902_1.bin', 'B5958AC72C71FB8405E080F52D378D02B484812B9F1010C8843727056BBFC998'),
                 @('mediatek/WIFI_MT7902_patch_mcu_1_1_hdr.bin', 'D73BA9E982F781221A2B9F10C42031F20A9DCE046929FC0D55C791A417EFE30A'),
                 @('LICENSES/LICENCE.mediatek', 'A90D3F66704D85889945FEC5525EA77622549DA83ACED1AAC99828383F8F1805'))) {
  Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/$($f[0])" `
           (Join-Path $mtFw (Split-Path $f[0] -Leaf)) $f[1]
}
"linux-firmware (MT7902) @ $($lfw.Substring(0, 7))"

# MT7922/MT7921 firmware from the same pinned linux-firmware commit.
$mtkFw = Join-Path $tp 'linux-firmware-mt7922'
New-Item -ItemType Directory -Force $mtkFw | Out-Null
foreach ($f in @(@('mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin', '5356256C3A361CE6A06165F67CB01B55AECAAC0E2F8D2D9CBDE6312C4CF1A91C'),
                 @('mediatek/WIFI_RAM_CODE_MT7922_1.bin', 'AE4DAB06CC1849682E254FE97183ED093C51382BACA9B3F8A00FD6809AB71884'),
                 @('mediatek/WIFI_MT7961_patch_mcu_1_2_hdr.bin', 'A276C06C2B772ADB50B86639D33C82824FF4C21D617FEB78CAEA74C040B873F6'),
                 @('mediatek/WIFI_RAM_CODE_MT7961_1.bin', 'B94217A951518A9C14095765F367BC5DD7698F2DC033941D6F18FC2EBD6A2AB9'),
                 @('LICENSES/LICENCE.mediatek', 'A90D3F66704D85889945FEC5525EA77622549DA83ACED1AAC99828383F8F1805'))) {
  Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/$($f[0])" `
           (Join-Path $mtkFw (Split-Path $f[0] -Leaf)) $f[1]
}
"linux-firmware (MT7922/MT7921) @ $($lfw.Substring(0, 7))"

$mt7925Fw = Join-Path $tp 'linux-firmware-mt7925'
New-Item -ItemType Directory -Force $mt7925Fw | Out-Null
foreach ($f in @(@('WIFI_RAM_CODE_MT7925_1_1.bin', '329C0E27F780550789E4EBA47452731B1723F69F9E67F525D0E50BF3CD2978AC'),
                 @('WIFI_MT7925_PATCH_MCU_1_1_hdr.bin', '67FF85F1A39D1A100A51ABD8E2A26EDD2F198D7052514B6B8981948B231E5016'))) {
  Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/mediatek/mt7925/$($f[0])" `
           (Join-Path $mt7925Fw $f[0]) $f[1]
}
"linux-firmware (MT7925) @ $($lfw.Substring(0, 7))"

# Realtek RTL8922AE firmware and licence from the same pinned linux-firmware commit.
Get-Rtw89Firmware

# Intel BE200 (GL/FM) and BE201 (Bz/FM) API 100 firmware (embeds PNVM in TLV 74).
$be200Fw = Join-Path $tp 'linux-firmware-iwlwifi-be200'
New-Item -ItemType Directory -Force $be200Fw | Out-Null
foreach ($f in @(@('intel/iwlwifi/iwlwifi-gl-c0-fm-c0-100.ucode', 'F8CC54927AE551025A7550CF2117BDDA30DC1F392EE925E5C60D80A9CDB0179B'),
                 @('intel/iwlwifi/iwlwifi-bz-b0-fm-c0-100.ucode', 'C6C8FB5B81172EBFA24D5E291C023479BDF56DD08F01FC0043BF6E438764B712'),
                 @('LICENSES/LICENCE.iwlwifi_firmware', '16D5040C7CF851FC693B7542E20870935B99802533EA1BFD231C377A2305E5C5'))) {
  Get-File "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/$lfw/$($f[0])" `
           (Join-Path $be200Fw (Split-Path $f[0] -Leaf)) $f[1]
}
"linux-firmware (Intel BE200/BE201) @ $($lfw.Substring(0, 7))"

# Wintun for awdld: winawdl's script checks its SHA-256 and WireGuard's signature.
if (-not (Test-Path "$tp\winawdl\deps\wintun\wintun.dll")) {
  & "$tp\winawdl\scripts\fetch-wintun.ps1"
}

$mingw = Join-Path $tp 'winlibs'
if (-not (Test-Path "$mingw\mingw64\bin\gcc.exe")) {
  New-Item -ItemType Directory -Force $mingw | Out-Null
  Get-File 'https://github.com/brechtsanders/winlibs_mingw/releases/download/16.2.0posix-23.1.3-14.0.0-ucrt-r3/winlibs-x86_64-posix-seh-gcc-16.2.0-mingw-w64ucrt-14.0.0-r3.zip' `
           "$mingw\mingw.zip" '3C69305081E4A647144339A936244FCF7D3D9E558319E1AD7BE2CD2886D4B6A1'
  Expand-Archive "$mingw\mingw.zip" $mingw -Force
}
'winlibs MinGW (GCC 16.2.0)'

$kitCandidates = @(
  (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' -ErrorAction SilentlyContinue).KitsRoot10,
  (Get-ItemProperty 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows Kits\Installed Roots' -ErrorAction SilentlyContinue).KitsRoot10,
  "${env:ProgramFiles(x86)}\Windows Kits\10"
) | Where-Object { $_ } | ForEach-Object { $_.TrimEnd('\') } | Select-Object -Unique
$kit = $kitCandidates | Where-Object { Test-Path "$_\Include\wdf\umdf" } | Select-Object -First 1
if (-not $kit) {
  $wdk = Join-Path $tp 'wdk-nuget'
  if (-not (Test-Path "$wdk\wdk\c")) {
    New-Item -ItemType Directory -Force $wdk | Out-Null
    Get-File 'https://www.nuget.org/api/v2/package/Microsoft.Windows.WDK.x64/10.0.26100.6584' "$wdk\wdk.nupkg" $null
    Copy-Item "$wdk\wdk.nupkg" "$wdk\wdk.zip"
    Expand-Archive "$wdk\wdk.zip" "$wdk\wdk" -Force
    Remove-Item "$wdk\wdk.zip"
  }
  'WDK 10.0.26100.6584 (NuGet)'
} else { 'WDK: installed' }
