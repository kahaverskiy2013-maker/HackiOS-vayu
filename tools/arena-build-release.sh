#!/bin/bash
set -euo pipefail
cd /home/nik/vayu-build/hackios
R=release
P="$R/HackiOS-vayu-iOS16.5-120Hz-FULL"
Z="$R/HackiOS-vayu-iOS16.5-120Hz-FULL.zip"
rm -rf "$P" "$Z" "$Z.sha256"
mkdir -p "$P"/{RECOVERY,images,runtime,host-linux,proof}
ln out/HackiOS-vayu-iOS16.5-boot.img "$P/images/boot.img"
ln out/stock-boot.img "$P/images/stock-boot.img"
ln userland/system.apfs.lsr-snowboard "$P/runtime/system.apfs"
ln userland/root.apfs.lsr-snowboard "$P/runtime/root.apfs"
cp "$R/HackiOS-vayu-iOS16.5-120Hz-RECOVERY.zip" "$P/RECOVERY/"
cp README-RU.txt "$P/"
cp host-linux/install-resident-120hz.sh "$P/host-linux/"
cp logs/arena-final-auto-screen.png "$P/proof/SpringBoard-SnowBoard.png"
cp logs/arena-final-aida64-screen.png "$P/proof/AIDA64-launched.png"
cp logs/arena-final-auto.log "$P/proof/autonomous-boot.log"
cp logs/arena-final-validation.txt "$P/proof/final-validation.txt"
cat > "$P/proof/AIDA64-PROVENANCE.txt" <<PROV
AIDA64 candidate embedded in runtime/system.apfs
Version/build: 1.61 / 908
Bundle ID: com.finalwire.aida64
Minimum iOS: 12.0
IPA SHA-1: 2deb2b135d4a48ae1cf10f27271755c25c20eaab
IPA SHA-256: e0f40ed1dadf9cb8cb9d1b3a1f43f116a0cc104847055a1cd7e25e87be8865f2
Source: Internet Archive item decrypt-download-com.finalwire.aida64, described as a
decrypted redistribution originating from decrypt.download. This is not an authorized App
Store export. Matching the archive hash proves identity with that item, not authenticity or safety.

Inspection before inclusion:
- ZIP integrity passed; bundle has 84 files and about 14 MiB.
- All 21 Mach-O files are ARM64 and unencrypted (cryptid 0).
- Dependencies are Apple system frameworks, bundled Swift runtimes, Firebase/Google frameworks;
  no Frida/Substrate/ElleKit/Satella/Rocket-style injection dependency was found.
- Embedded signing metadata names team P5WT8H68F2 and the expected bundle identifier.
- CMS verifies its CodeDirectory, but decrypted executable/framework page hashes do not all match
  the original CodeDirectories, as expected after FairPlay decryption/modification. Therefore the
  original App Store signature does not authenticate the redistributed executable bytes.
- Runtime launch was tested on this build. Static inspection cannot establish that it is malware-free.
PROV
cd "$P"
find . -type f ! -name CHECKSUMS.sha256 -print0 | sort -z | xargs -0 sha256sum > CHECKSUMS.sha256
sha256sum -c CHECKSUMS.sha256
cd /home/nik/vayu-build/hackios/"$R"
zip -0 -r "$(basename "$Z")" "$(basename "$P")"
unzip -t "$(basename "$Z")"
sha256sum "$(basename "$Z")" > "$(basename "$Z").sha256"
stat -c "%s %n" "$(basename "$Z")" "$(basename "$Z").sha256"
